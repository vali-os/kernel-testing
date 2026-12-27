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
 * GLES window test: the steps. It draws moving frames with GLES 2 into the
 * window of display output 0 (EGL platform vali, docs/mesa-egl-window-design.md)
 * and checks the pixels, the sequence numbers of the display and the pace. See
 * README.md next to this file for the lines and the picture.
 *
 * The steps of a round, in order. Each one logs one line with what it saw, or
 * fails:
 * 1. display: eglGetDisplay for the native platform.
 * 2. initialize: eglInitialize, which opens the V3D device and the display.
 *    Both drivers may still start when this runs during boot, so a failure
 *    is tried again for up to 10 seconds.
 * 3. sync-values, choose-config, create-context, create-window, make-current:
 *    the call that reads the sequence numbers, and a GLES 2 context on the
 *    window. Making the window turns the output on with a black picture.
 * 4. refresh-rate: the mode of the window, from the display service (display_mode.c).
 *    Every time that the test judges follows from its refresh rate. This step cannot
 *    fail: without an answer the test goes on with 60 Hz.
 * 5. renderer: the GL renderer and version strings. With Mesa's software renderer
 *    (llvmpipe) step 8 draws a fixed number of frames, and a frame may take as long
 *    as it needs.
 * 6. build-scene: the shaders and the triangle.
 * 7. check-frames: the first frames. After the drawing of each one the check
 *    reads pixels back with glReadPixels (window_scene.h), then swaps.
 * 8. timed-frames: frames without reading back. The lines give the sequence
 *    and the time of each frame.
 * 9. How a window can end, one way in each round:
 *    - Round 1, new-window: the window is destroyed and made again, with the
 *      same context. The first frames of the new window are checked as in
 *      step 7, and about one second of frames follows.
 *    - Round 2, terminate-current: eglTerminate while the window is current.
 *      Swaps fail from then on, and eglReleaseThread ends the window and the
 *      display. start-again then opens the display once more, makes a window,
 *      and destroys it.
 * 10. release: every object, the context, the window and the display, also
 *    after a failed step.
 *
 * The test has two rounds. The second one shows that everything can start again
 * after the first one ended. Its background has another colour. The last line
 * is the summary, "gles-window: PASS" or "gles-window: FAIL at round <n>
 * <step>: <reason>". It names the first step that failed.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "gleswindow.h"
#include "window_scene.h"

// The native window of output 0: the output index plus one.
#define __NATIVE_WINDOW ((EGLNativeWindowType)1)

// How long eglInitialize is tried again, and how often at most. One try takes
// 2 seconds when no graphics driver is there.
#define __START_LIMIT_MS 10000U
#define __START_TRIES    8U

#define __ROUNDS       2U
#define __CHECK_FRAMES 8U

// How long the new window of round 1 shows frames after its checked ones.
#define __NEW_WINDOW_SECONDS 1U

// The refresh rate that counts when the display service does not tell it: 60 Hz.
#define __DEFAULT_REFRESH_MILLIHERTZ 60000U

// The timed frames of a round with a software renderer.
#define __SOFTWARE_FRAMES 60U

// The name of Mesa's software renderer in GL_RENDERER.
#define __SOFTWARE_RENDERER "llvmpipe"

// Frames in one line of the timed-frames step.
#define __LINE_FRAMES 10U

// Longest text taken from EGL or GL into one line.
#define __TEXT_BYTES 100

// How much of a shader or program log is read.
#define __INFO_LOG_BYTES 512

/** How far the EGL display got. It decides what the release step undoes. */
enum __DisplayState {
    __DisplayNone,
    __DisplayOpened,
    __DisplayInitialized
};

/** Who draws the frames. It decides how many timed frames there are, and how slow they may be. */
enum __Renderer {
    __RendererGpu,
    __RendererSoftware
};

/**
 * @brief The times of a frame that follow from the refresh rate of the window.
 * RefreshMillihertz: The refresh rate. 60 Hz is 60000.
 * LateUs: A frame that took longer than one and a half refreshes counts as late.
 * MeanMinUs, MeanMaxUs: The mean time of a frame must stay between these limits.
 *                       Below the first one, 96 percent of a refresh, the frames
 *                       are not paced by the display. Above the second one, one
 *                       and a half refreshes, most frames miss a refresh. A
 *                       software renderer has only the first limit.
 */
struct __Pace {
    uint32_t RefreshMillihertz;
    uint32_t LateUs;
    uint32_t MeanMinUs;
    uint32_t MeanMaxUs;
};

/** How the window of a round ends, see step 9 in the head comment. */
enum __WindowEnd {
    __WindowEndNewWindow,
    __WindowEndTerminateCurrent
};

/**
 * @brief What one round draws.
 * Background: The colour of the background, 0x00RRGGBB.
 * TimedSeconds: How long the timed-frames step draws when no frame is late. With a
 *               software renderer it draws __SOFTWARE_FRAMES frames instead.
 * End: How the window ends.
 */
struct __RoundPlan {
    uint32_t         Background;
    uint32_t         TimedSeconds;
    enum __WindowEnd End;
};

/**
 * @brief The newest answer of eglGetSyncValuesCHROMIUM.
 * Time: When the display took the picture, in microseconds.
 * Sequence: The number the display gave it. The display counts every picture.
 * Frames: The frames of the window that the display has taken.
 */
struct __SyncValues {
    EGLuint64KHR Time;
    EGLuint64KHR Sequence;
    EGLuint64KHR Frames;
};

/**
 * @brief The frames of one line of the timed-frames step, and the totals.
 * StepFrame: The first frame of the step.
 * Count, FirstFrame, FirstSequence: The frames the line has so far, and the
 *                                   numbers of the first one.
 * Times: The time of each of them, in microseconds.
 * Total, TotalFrames, Late, Longest: Over the whole step.
 */
struct __Timing {
    uint64_t StepFrame;
    uint32_t Count;
    uint64_t FirstFrame;
    uint64_t FirstSequence;
    uint32_t Times[__LINE_FRAMES];
    uint64_t Total;
    uint32_t TotalFrames;
    uint32_t Late;
    uint32_t Longest;
};

/**
 * @brief Everything a round created. Names that are 0 (GL) or EGL_NO_* were
 * not created.
 * Round: The number of the round, from 1.
 * Display, DisplayState: The display and how far it got.
 * Config, Context, Surface: The configuration, the context and the window.
 * GetSyncValues: eglGetSyncValuesCHROMIUM.
 * Sync: Its newest answer.
 * Pace: The times that a frame of the window may take.
 * Renderer: Who draws, from the renderer step.
 * Scene: The size of the window and the next frame.
 * Vertices, VertexShader, FragmentShader, Program: The triangle.
 * Placement, Color: The uniforms of the program.
 */
struct __Window {
    uint32_t                        Round;
    EGLDisplay                      Display;
    enum __DisplayState             DisplayState;
    EGLConfig                       Config;
    EGLContext                      Context;
    EGLSurface                      Surface;
    PFNEGLGETSYNCVALUESCHROMIUMPROC GetSyncValues;
    struct __SyncValues             Sync;
    struct __Pace                   Pace;
    enum __Renderer                 Renderer;
    struct GlesWindowScene          Scene;
    GLuint                          Vertices;
    GLuint                          VertexShader;
    GLuint                          FragmentShader;
    GLuint                          Program;
    GLint                           Placement;
    GLint                           Color;
};

static const struct __RoundPlan g_rounds[__ROUNDS] = {
    { 0x00203050U, 10U, __WindowEndNewWindow },
    { 0x00502030U, 5U, __WindowEndTerminateCurrent }
};

// placement.xy is the middle of the triangle, and placement.zw half its size,
// in the coordinates of the window from -1 to 1.
static const char* g_vertexShader =
    "attribute vec2 position;\n"
    "uniform vec4 placement;\n"
    "void main() { gl_Position = vec4(placement.xy + position * placement.zw, 0.0, 1.0); }\n";

static const char* g_fragmentShader =
    "precision mediump float;\n"
    "uniform vec4 color;\n"
    "void main() { gl_FragColor = color; }\n";

/////////////////////////////////////////////////////////////////////////////
// Failures.

/** Records a failed step and logs it. Only the first one is kept. */
static void
__Fail(
    _InOut_ struct GlesWindowResult* result,
    _In_    const struct __Window*   window,
    _In_    const char*              step,
    _In_    const char*              format,
    ...)
{
    char    reason[GLES_WINDOW_REASON_BYTES];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(reason, sizeof(reason), format, arguments);
    va_end(arguments);

    GlesWindowLog(GlesWindowError, "%s: round %u: %s: %s", GLES_WINDOW_PREFIX, window->Round, step, reason);
    if (result->Verdict == GlesWindowFailed) {
        return;
    }
    result->Verdict = GlesWindowFailed;
    result->Round = window->Round;
    result->Step = step;
    memcpy(result->Reason, reason, sizeof(reason));
}

static const char*
__EglErrorName(
    _In_ EGLint error)
{
    switch (error) {
        case EGL_SUCCESS:           return "EGL_SUCCESS";
        case EGL_NOT_INITIALIZED:   return "EGL_NOT_INITIALIZED";
        case EGL_BAD_ACCESS:        return "EGL_BAD_ACCESS";
        case EGL_BAD_ALLOC:         return "EGL_BAD_ALLOC";
        case EGL_BAD_ATTRIBUTE:     return "EGL_BAD_ATTRIBUTE";
        case EGL_BAD_CONFIG:        return "EGL_BAD_CONFIG";
        case EGL_BAD_CONTEXT:       return "EGL_BAD_CONTEXT";
        case EGL_BAD_DISPLAY:       return "EGL_BAD_DISPLAY";
        case EGL_BAD_MATCH:         return "EGL_BAD_MATCH";
        case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
        case EGL_BAD_PARAMETER:     return "EGL_BAD_PARAMETER";
        case EGL_BAD_SURFACE:       return "EGL_BAD_SURFACE";
        case EGL_CONTEXT_LOST:      return "EGL_CONTEXT_LOST";
        default:                    return "unknown";
    }
}

/** Records a failed EGL call with the EGL error it left. Returns false. */
static bool
__EglFailed(
    _InOut_ struct GlesWindowResult* result,
    _In_    const struct __Window*   window,
    _In_    const char*              step,
    _In_    const char*              call)
{
    EGLint error = eglGetError();

    __Fail(result, window, step, "%s failed, EGL error 0x%04x (%s)", call, (unsigned)error, __EglErrorName(error));
    return false;
}

/**
 * @brief Checks the GL error after the calls of a step. Records a failure when
 * there is one.
 * @return true when GL reports no error.
 */
static bool
__GlCheck(
    _InOut_ struct GlesWindowResult* result,
    _In_    const struct __Window*   window,
    _In_    const char*              step,
    _In_    const char*              calls)
{
    GLenum error = glGetError();

    if (error == GL_NO_ERROR) {
        return true;
    }
    __Fail(result, window, step, "%s left GL error 0x%04x", calls, (unsigned)error);
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// The EGL steps.

static bool
__DisplayStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    window->Display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (window->Display == EGL_NO_DISPLAY) {
        return __EglFailed(result, window, "display", "eglGetDisplay(EGL_DEFAULT_DISPLAY)");
    }
    window->DisplayState = __DisplayOpened;
    GlesWindowLog(GlesWindowNotice, "%s: round %u: display: ok", GLES_WINDOW_PREFIX, window->Round);
    return true;
}

static bool
__InitializeStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    uint64_t started = GlesWindowNowMs();
    uint64_t elapsed;
    uint32_t tries;
    EGLint   major = 0;
    EGLint   minor = 0;
    EGLint   error;

    for (tries = 1;; tries++) {
        if (eglInitialize(window->Display, &major, &minor)) {
            break;
        }
        error = eglGetError();
        elapsed = GlesWindowNowMs() - started;
        if (error != EGL_NOT_INITIALIZED || tries == __START_TRIES || elapsed >= __START_LIMIT_MS) {
            __Fail(result, window, "initialize",
                   "eglInitialize failed after %llu ms and %u tries, EGL error 0x%04x (%s)",
                   (unsigned long long)elapsed, tries, (unsigned)error, __EglErrorName(error));
            return false;
        }
        GlesWindowLog(GlesWindowWarning, "%s: round %u: initialize: try %u failed after %llu ms, trying again",
                      GLES_WINDOW_PREFIX, window->Round, tries, (unsigned long long)elapsed);
    }

    elapsed = GlesWindowNowMs() - started;
    window->DisplayState = __DisplayInitialized;
    GlesWindowLog(GlesWindowNotice, "%s: round %u: initialize: ok, EGL %d.%d after %llu ms on try %u",
                  GLES_WINDOW_PREFIX, window->Round, major, minor, (unsigned long long)elapsed, tries);
    return true;
}

/** The sequence numbers of the display come from EGL_CHROMIUM_sync_control. */
static bool
__SyncValuesStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    const char* extensions = eglQueryString(window->Display, EGL_EXTENSIONS);

    if (extensions == NULL) {
        return __EglFailed(result, window, "sync-values", "eglQueryString(EGL_EXTENSIONS)");
    }
    if (strstr(extensions, "EGL_CHROMIUM_sync_control") == NULL) {
        __Fail(result, window, "sync-values",
               "the display has no EGL_CHROMIUM_sync_control, so it is no display window");
        return false;
    }
    window->GetSyncValues = (PFNEGLGETSYNCVALUESCHROMIUMPROC)eglGetProcAddress("eglGetSyncValuesCHROMIUM");
    if (window->GetSyncValues == NULL) {
        __Fail(result, window, "sync-values", "eglGetProcAddress found no eglGetSyncValuesCHROMIUM");
        return false;
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: sync-values: ok", GLES_WINDOW_PREFIX, window->Round);
    return true;
}

/** Finds a configuration. It is valid until eglTerminate. */
static bool
__ChooseConfig(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result,
    _In_    const char*              step)
{
    static const EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_NONE
    };
    EGLint count = 0;

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        return __EglFailed(result, window, step, "eglBindAPI(EGL_OPENGL_ES_API)");
    }
    if (!eglChooseConfig(window->Display, configAttributes, &window->Config, 1, &count)) {
        return __EglFailed(result, window, step, "eglChooseConfig");
    }
    if (count == 0) {
        __Fail(result, window, step, "no configuration draws into a window with GLES 2");
        return false;
    }
    return true;
}

static bool
__ContextSteps(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    static const EGLint contextAttributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };

    if (!__ChooseConfig(window, result, "choose-config")) {
        return false;
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: choose-config: ok", GLES_WINDOW_PREFIX, window->Round);

    window->Context = eglCreateContext(window->Display, window->Config, EGL_NO_CONTEXT, contextAttributes);
    if (window->Context == EGL_NO_CONTEXT) {
        return __EglFailed(result, window, "create-context", "eglCreateContext(GLES 2)");
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: create-context: ok, GLES 2", GLES_WINDOW_PREFIX, window->Round);
    return true;
}

/** Makes the window. Its frames count from 0 again. */
static bool
__MakeWindow(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result,
    _In_    const char*              step)
{
    window->Scene.Frame = 0;
    window->Surface = eglCreateWindowSurface(window->Display, window->Config, __NATIVE_WINDOW, NULL);
    if (window->Surface == EGL_NO_SURFACE) {
        return __EglFailed(result, window, step, "eglCreateWindowSurface(window 1)");
    }
    return true;
}

static bool
__CreateWindowStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    uint64_t started = GlesWindowNowMs();
    EGLint   width = 0;
    EGLint   height = 0;

    if (!__MakeWindow(window, result, "create-window")) {
        return false;
    }
    if (!eglQuerySurface(window->Display, window->Surface, EGL_WIDTH, &width) ||
        !eglQuerySurface(window->Display, window->Surface, EGL_HEIGHT, &height)) {
        return __EglFailed(result, window, "create-window", "eglQuerySurface");
    }
    if (width < (EGLint)GLES_WINDOW_MIN_WIDTH || height < (EGLint)GLES_WINDOW_MIN_HEIGHT) {
        __Fail(result, window, "create-window", "the window is only %dx%d", width, height);
        return false;
    }
    window->Scene.Width = (uint32_t)width;
    window->Scene.Height = (uint32_t)height;
    GlesWindowLog(GlesWindowNotice, "%s: round %u: create-window: ok, %dx%d after %llu ms, the screen is black",
                  GLES_WINDOW_PREFIX, window->Round, width, height,
                  (unsigned long long)(GlesWindowNowMs() - started));

    if (!eglMakeCurrent(window->Display, window->Surface, window->Surface, window->Context)) {
        return __EglFailed(result, window, "make-current", "eglMakeCurrent");
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: make-current: ok", GLES_WINDOW_PREFIX, window->Round);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The scene.

static bool
__RendererStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    const GLubyte* renderer = glGetString(GL_RENDERER);
    const GLubyte* version = glGetString(GL_VERSION);

    if (renderer == NULL || version == NULL) {
        __Fail(result, window, "renderer", "glGetString returned nothing, GL error 0x%04x", (unsigned)glGetError());
        return false;
    }
    window->Renderer = strstr((const char*)renderer, __SOFTWARE_RENDERER) != NULL ? __RendererSoftware : __RendererGpu;
    GlesWindowLog(GlesWindowNotice, "%s: round %u: renderer: ok, %.*s, %.*s", GLES_WINDOW_PREFIX, window->Round,
                  __TEXT_BYTES, (const char*)renderer, __TEXT_BYTES, (const char*)version);
    return true;
}

static bool
__CompileShader(
    _In_    const struct __Window*   window,
    _InOut_ struct GlesWindowResult* result,
    _In_    GLenum                   type,
    _In_    const char*              source,
    _In_    const char*              what,
    _Out_   GLuint*                  shaderOut)
{
    char  log[__INFO_LOG_BYTES] = { 0 };
    GLint compiled = GL_FALSE;

    *shaderOut = glCreateShader(type);
    if (*shaderOut == 0) {
        __Fail(result, window, "build-scene", "glCreateShader returned nothing, GL error 0x%04x",
               (unsigned)glGetError());
        return false;
    }
    glShaderSource(*shaderOut, 1, &source, NULL);
    glCompileShader(*shaderOut);
    glGetShaderiv(*shaderOut, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        glGetShaderInfoLog(*shaderOut, sizeof(log), NULL, log);
        __Fail(result, window, "build-scene", "the %s shader did not compile: %.*s", what, __TEXT_BYTES, log);
        return false;
    }
    return __GlCheck(result, window, "build-scene", "compiling a shader");
}

static bool
__BuildSceneStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    // The tip in the middle of the top side, and the base on the bottom side.
    static const GLfloat triangle[] = { 0.0f, 1.0f, -1.0f, -1.0f, 1.0f, -1.0f };
    char  log[__INFO_LOG_BYTES] = { 0 };
    GLint linked = GL_FALSE;

    if (!__CompileShader(window, result, GL_VERTEX_SHADER, g_vertexShader, "vertex", &window->VertexShader) ||
        !__CompileShader(window, result, GL_FRAGMENT_SHADER, g_fragmentShader, "fragment", &window->FragmentShader)) {
        return false;
    }
    window->Program = glCreateProgram();
    if (window->Program == 0) {
        __Fail(result, window, "build-scene", "glCreateProgram returned nothing, GL error 0x%04x",
               (unsigned)glGetError());
        return false;
    }
    glAttachShader(window->Program, window->VertexShader);
    glAttachShader(window->Program, window->FragmentShader);
    glBindAttribLocation(window->Program, 0, "position");
    glLinkProgram(window->Program);
    glGetProgramiv(window->Program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        glGetProgramInfoLog(window->Program, sizeof(log), NULL, log);
        __Fail(result, window, "build-scene", "the program did not link: %.*s", __TEXT_BYTES, log);
        return false;
    }
    window->Placement = glGetUniformLocation(window->Program, "placement");
    window->Color = glGetUniformLocation(window->Program, "color");
    if (window->Placement < 0 || window->Color < 0) {
        __Fail(result, window, "build-scene", "the program has no uniform \"placement\" or \"color\"");
        return false;
    }
    glUseProgram(window->Program);

    glGenBuffers(1, &window->Vertices);
    glBindBuffer(GL_ARRAY_BUFFER, window->Vertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);
    glViewport(0, 0, (GLsizei)window->Scene.Width, (GLsizei)window->Scene.Height);
    if (!__GlCheck(result, window, "build-scene", "the triangle")) {
        return false;
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: build-scene: ok, background 0x%06x", GLES_WINDOW_PREFIX,
                  window->Round, window->Scene.Background);
    return true;
}

/** One channel of a 0x00RRGGBB colour as the float GL takes. */
static float
__Channel(
    _In_ uint32_t color,
    _In_ unsigned shift)
{
    return (float)((color >> shift) & 0xFFU) / 255.0f;
}

/** Clears the pixels inside the scissor rectangle, or all without one. */
static void
__Clear(
    _In_ uint32_t color)
{
    glClearColor(__Channel(color, 16), __Channel(color, 8), __Channel(color, 0), 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

/** Draws the frame Scene.Frame. OpenGL counts rows from the bottom. */
static void
__DrawFrame(
    _In_ const struct __Window* window)
{
    const struct GlesWindowScene* scene = &window->Scene;
    struct GlesWindowSquare       square;
    float                         halfWidth = (float)scene->Width / 2.0f;
    float                         halfHeight = (float)scene->Height / 2.0f;
    float                         halfShape = (float)GLES_WINDOW_SHAPE / 2.0f;
    uint32_t                      corner;

    glDisable(GL_SCISSOR_TEST);
    __Clear(scene->Background);

    glEnable(GL_SCISSOR_TEST);
    for (corner = 0; corner < GLES_WINDOW_CORNERS; corner++) {
        square = GlesWindowCorner(scene, corner);
        glScissor((GLint)square.Left, (GLint)(scene->Height - square.Top - GLES_WINDOW_CORNER),
                  (GLsizei)GLES_WINDOW_CORNER, (GLsizei)GLES_WINDOW_CORNER);
        __Clear(square.Color);
    }
    glDisable(GL_SCISSOR_TEST);

    square = GlesWindowShape(scene);
    glUniform4f(window->Placement, ((float)square.Left + halfShape) / halfWidth - 1.0f,
                1.0f - ((float)square.Top + halfShape) / halfHeight, halfShape / halfWidth, halfShape / halfHeight);
    glUniform4f(window->Color, __Channel(square.Color, 16), __Channel(square.Color, 8), __Channel(square.Color, 0),
                1.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

/////////////////////////////////////////////////////////////////////////////
// The pace of a window.

static struct __Pace
__PaceOf(
    _In_ uint32_t refreshMillihertz)
{
    uint32_t      refreshUs = (uint32_t)((UINT64_C(1000000000) + refreshMillihertz / 2U) / refreshMillihertz);
    struct __Pace pace = {
        .RefreshMillihertz = refreshMillihertz,
        .LateUs = refreshUs * 3U / 2U,
        .MeanMinUs = (uint32_t)((uint64_t)refreshUs * 96U / 100U),
        .MeanMaxUs = refreshUs * 3U / 2U
    };
    return pace;
}

/**
 * @brief Reads the refresh rate of the window from the display service. A window keeps
 * its mode, so one read in each round is enough. The round goes on with 60 Hz when the
 * service does not tell it, as the rate only judges the times.
 */
static void
__PaceStep(
    _InOut_ struct __Window* window)
{
    struct GlesWindowMode mode = { 0 };
    const char*           step = NULL;
    oserr_t               status;

    status = GlesWindowReadMode(window->Scene.Width, window->Scene.Height, &mode, &step);
    if (status != OS_EOK) {
        window->Pace = __PaceOf(__DEFAULT_REFRESH_MILLIHERTZ);
        GlesWindowLog(GlesWindowWarning, "%s: round %u: refresh-rate: not known, %s failed: %u, going on with %u mHz",
                      GLES_WINDOW_PREFIX, window->Round, step, status, window->Pace.RefreshMillihertz);
        return;
    }
    window->Pace = __PaceOf(mode.RefreshMillihertz);
    GlesWindowLog(GlesWindowNotice, "%s: round %u: refresh-rate: ok, mode %u is %ux%u at %u mHz", GLES_WINDOW_PREFIX,
                  window->Round, mode.Index, window->Scene.Width, window->Scene.Height, window->Pace.RefreshMillihertz);
}

/** The frames that a window shows in some seconds, to the nearest one. */
static uint32_t
__FramesIn(
    _In_ const struct __Pace* pace,
    _In_ uint32_t             seconds)
{
    return (uint32_t)(((uint64_t)pace->RefreshMillihertz * seconds + 500U) / 1000U);
}

/**
 * @brief Checks the mean time of the timed frames. Every renderer must wait for the display, so
 * no mean may be too short. Only a GPU must be fast enough: how long a CPU takes to draw says
 * nothing about the window.
 */
static bool
__CheckMean(
    _In_    const struct __Window*   window,
    _InOut_ struct GlesWindowResult* result,
    _In_    uint32_t                 mean)
{
    const struct __Pace* pace = &window->Pace;

    if (window->Renderer == __RendererSoftware) {
        if (mean < pace->MeanMinUs) {
            __Fail(result, window, "timed-frames", "a frame took %u us on average, expected at least %u us at %u mHz",
                   mean, pace->MeanMinUs, pace->RefreshMillihertz);
            return false;
        }
        return true;
    }
    if (mean < pace->MeanMinUs || mean > pace->MeanMaxUs) {
        __Fail(result, window, "timed-frames", "a frame took %u us on average, expected %u to %u us at %u mHz", mean,
               pace->MeanMinUs, pace->MeanMaxUs, pace->RefreshMillihertz);
        return false;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The frames.

/**
 * @brief Reads the checked pixels of the frame that was just drawn. The first
 * read waits until the GPU has drawn it.
 */
static bool
__CheckPixels(
    _In_    const struct __Window*   window,
    _InOut_ struct GlesWindowResult* result,
    _In_    const char*              step)
{
    struct GlesWindowPoint points[GLES_WINDOW_POINTS];
    uint8_t                pixel[4];
    uint32_t               color;
    uint32_t               i;

    GlesWindowCheckPoints(&window->Scene, points);
    for (i = 0; i < GLES_WINDOW_POINTS; i++) {
        // Bytes that glReadPixels does not write stay at 0xA5.
        memset(pixel, 0xA5, sizeof(pixel));
        glReadPixels((GLint)points[i].X, (GLint)(window->Scene.Height - 1U - points[i].Y), 1, 1, GL_RGBA,
                     GL_UNSIGNED_BYTE, pixel);
        if (!__GlCheck(result, window, step, "glReadPixels")) {
            return false;
        }
        color = ((uint32_t)pixel[0] << 16) | ((uint32_t)pixel[1] << 8) | pixel[2];
        if (color != points[i].Color) {
            __Fail(result, window, step, "frame %u: the %s at (%u,%u) is 0x%06x, expected 0x%06x",
                   window->Scene.Frame, points[i].Name, points[i].X, points[i].Y, color, points[i].Color);
            return false;
        }
    }
    return true;
}

/**
 * @brief Swaps, and checks what the display reports afterwards.
 *
 * When a swap returns, the frame before it is on the screen, so the display took
 * all frames except perhaps the one of this swap. When the program was held up
 * inside the swap, the display can have taken that one too. The next swap then
 * sees no new frame, and a swap can also see two. The display gives each
 * picture the next sequence number, so the sequence must grow by the number of
 * new frames. Otherwise a picture was lost, or something else was shown.
 *
 * @param framesOut Receives how many more frames the display took: 0, 1 or 2.
 * @param timeOut Receives the time they took together, in microseconds.
 */
static bool
__SwapFrame(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result,
    _In_    const char*              step,
    _Out_   uint32_t*                framesOut,
    _Out_   uint32_t*                timeOut)
{
    struct __SyncValues before = window->Sync;
    struct __SyncValues after = { 0 };
    uint64_t            newFrames;
    EGLint              error;

    *framesOut = 0;
    *timeOut = 0;
    if (!eglSwapBuffers(window->Display, window->Surface)) {
        error = eglGetError();
        __Fail(result, window, step, "frame %u: eglSwapBuffers failed, EGL error 0x%04x (%s)", window->Scene.Frame,
               (unsigned)error, __EglErrorName(error));
        return false;
    }
    if (!window->GetSyncValues(window->Display, window->Surface, &after.Time, &after.Sequence, &after.Frames)) {
        return __EglFailed(result, window, step, "eglGetSyncValuesCHROMIUM");
    }
    window->Sync = after;

    // Frames count from 0, so Scene.Frame frames came before this one.
    if (after.Frames < window->Scene.Frame || after.Frames > (uint64_t)window->Scene.Frame + 1U) {
        __Fail(result, window, step, "frame %u: the display took %llu frames, expected %u or %u", window->Scene.Frame,
               (unsigned long long)after.Frames, window->Scene.Frame, window->Scene.Frame + 1U);
        return false;
    }

    // The first swap waits for the black picture, which counts as no frame.
    // Before it there is nothing to compare with.
    if (window->Scene.Frame == 0) {
        if (after.Sequence == 0) {
            __Fail(result, window, step, "the first swap did not wait for the black picture");
            return false;
        }
        window->Scene.Frame++;
        return true;
    }
    newFrames = after.Frames - before.Frames;
    if (after.Frames < before.Frames || after.Sequence - before.Sequence != newFrames) {
        __Fail(result, window, step, "frame %u: the sequence went from %llu to %llu, and the frames from %llu to %llu",
               window->Scene.Frame, (unsigned long long)before.Sequence, (unsigned long long)after.Sequence,
               (unsigned long long)before.Frames, (unsigned long long)after.Frames);
        return false;
    }
    if (newFrames != 0 ? after.Time <= before.Time : after.Time != before.Time) {
        __Fail(result, window, step, "frame %u: the time went from %llu us to %llu us for %llu new frames",
               window->Scene.Frame, (unsigned long long)before.Time, (unsigned long long)after.Time,
               (unsigned long long)newFrames);
        return false;
    }
    *framesOut = (uint32_t)newFrames;
    *timeOut = (uint32_t)(after.Time - before.Time);
    window->Scene.Frame++;
    return true;
}

/** Draws, checks and shows __CHECK_FRAMES frames. */
static bool
__CheckFrames(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result,
    _In_    const char*              step)
{
    uint32_t frames;
    uint32_t time;
    uint32_t i;

    for (i = 0; i < __CHECK_FRAMES; i++) {
        __DrawFrame(window);
        if (!__GlCheck(result, window, step, "drawing") || !__CheckPixels(window, result, step) ||
            !__SwapFrame(window, result, step, &frames, &time)) {
            return false;
        }
    }
    return true;
}

static bool
__CheckFramesStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    if (!__CheckFrames(window, result, "check-frames")) {
        return false;
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: check-frames: ok, %u pixels in each of %u frames, sequence %llu",
                  GLES_WINDOW_PREFIX, window->Round, GLES_WINDOW_POINTS, __CHECK_FRAMES,
                  (unsigned long long)window->Sync.Sequence);
    return true;
}

/** Writes the line of the frames collected so far and starts a new one. */
static void
__LogTiming(
    _In_    const struct __Window* window,
    _InOut_ struct __Timing*       timing)
{
    // Seven characters for each time below a second, and one for the end.
    char     text[__LINE_FRAMES * 8U + 1U] = { 0 };
    size_t   length = 0;
    uint32_t i;

    if (timing->Count == 0) {
        return;
    }
    for (i = 0; i < timing->Count && length < sizeof(text); i++) {
        length += (size_t)snprintf(&text[length], sizeof(text) - length, " %u.%u", timing->Times[i] / 1000U,
                                   timing->Times[i] % 1000U / 100U);
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: frames %llu-%llu, sequence %llu-%llu, ms%s", GLES_WINDOW_PREFIX,
                  window->Round, (unsigned long long)timing->FirstFrame,
                  (unsigned long long)(timing->FirstFrame + timing->Count - 1U),
                  (unsigned long long)timing->FirstSequence,
                  (unsigned long long)(timing->FirstSequence + timing->Count - 1U), text);
    timing->Count = 0;
}

/**
 * @brief Adds frames that the display took. When one swap saw several, each
 * gets the same part of the time. Frames of the step before, which the display
 * took during this step, are left out.
 */
static void
__AddTiming(
    _In_    const struct __Window* window,
    _InOut_ struct __Timing*       timing,
    _In_    uint32_t               frames,
    _In_    uint32_t               time)
{
    uint64_t frame;
    uint32_t each;
    uint32_t i;

    for (i = 0; i < frames; i++) {
        each = time / frames;
        // The newest frame has the number Sync.Frames, counted from 1.
        frame = window->Sync.Frames - frames + i;
        if (frame < timing->StepFrame) {
            continue;
        }
        if (timing->Count == 0) {
            timing->FirstFrame = frame;
            timing->FirstSequence = window->Sync.Sequence - frames + i + 1U;
        }
        timing->Times[timing->Count++] = each;
        timing->Total += each;
        timing->TotalFrames++;
        timing->Late += each > window->Pace.LateUs ? 1U : 0U;
        timing->Longest = each > timing->Longest ? each : timing->Longest;
        if (timing->Count == __LINE_FRAMES) {
            __LogTiming(window, timing);
        }
    }
}

static bool
__TimedFramesStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result,
    _In_    uint32_t                 seconds)
{
    struct __Timing timing = { .StepFrame = window->Scene.Frame };
    uint32_t        frames;
    uint32_t        time;
    uint32_t        mean;
    uint32_t        count;
    uint32_t        i;

    count = window->Renderer == __RendererSoftware ? __SOFTWARE_FRAMES : __FramesIn(&window->Pace, seconds);
    for (i = 0; i < count; i++) {
        __DrawFrame(window);
        if (!__GlCheck(result, window, "timed-frames", "drawing") ||
            !__SwapFrame(window, result, "timed-frames", &frames, &time)) {
            __LogTiming(window, &timing);
            return false;
        }
        __AddTiming(window, &timing, frames, time);
    }
    __LogTiming(window, &timing);

    mean = (uint32_t)(timing.Total / timing.TotalFrames);
    if (!__CheckMean(window, result, mean)) {
        return false;
    }
    GlesWindowLog(GlesWindowNotice,
                  "%s: round %u: timed-frames: ok, %u frames, %u us on average, longest %u us, %u of them late",
                  GLES_WINDOW_PREFIX, window->Round, timing.TotalFrames, mean, timing.Longest, timing.Late);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The ways a window ends.

/**
 * @brief Destroys the window and makes it again, on the same display and with
 * the same context.
 *
 * The screen keeps the last frame until the new window shows its black
 * picture. The context still has the program and the triangle.
 */
static bool
__NewWindowStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    uint64_t   started = GlesWindowNowMs();
    uint64_t   elapsed;
    EGLSurface old = window->Surface;
    uint32_t   frames;
    uint32_t   time;
    uint32_t   count = __FramesIn(&window->Pace, __NEW_WINDOW_SECONDS);
    uint32_t   i;

    if (!eglMakeCurrent(window->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
        return __EglFailed(result, window, "new-window", "eglMakeCurrent(EGL_NO_CONTEXT)");
    }
    window->Surface = EGL_NO_SURFACE;
    if (!eglDestroySurface(window->Display, old)) {
        return __EglFailed(result, window, "new-window", "eglDestroySurface");
    }
    if (!__MakeWindow(window, result, "new-window")) {
        return false;
    }
    if (!eglMakeCurrent(window->Display, window->Surface, window->Surface, window->Context)) {
        return __EglFailed(result, window, "new-window", "eglMakeCurrent");
    }
    elapsed = GlesWindowNowMs() - started;

    if (!__CheckFrames(window, result, "new-window")) {
        return false;
    }
    for (i = 0; i < count; i++) {
        __DrawFrame(window);
        if (!__GlCheck(result, window, "new-window", "drawing") ||
            !__SwapFrame(window, result, "new-window", &frames, &time)) {
            return false;
        }
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: new-window: ok, made again after %llu ms, %u frames shown",
                  GLES_WINDOW_PREFIX, window->Round, (unsigned long long)elapsed,
                  __CHECK_FRAMES + count);
    return true;
}

/**
 * @brief Calls eglTerminate while the window is current, and releases the window
 * afterwards.
 *
 * EGL keeps a current window. So the last frame stays on the screen, a swap
 * fails with EGL_NOT_INITIALIZED, and the display closes when the thread lets go
 * of the context.
 */
static bool
__TerminateCurrentStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    uint64_t started = GlesWindowNowMs();
    EGLint   error;

    if (!eglTerminate(window->Display)) {
        return __EglFailed(result, window, "terminate-current", "eglTerminate");
    }
    // eglTerminate released the names of the context and the window as well.
    window->DisplayState = __DisplayOpened;
    window->Context = EGL_NO_CONTEXT;

    if (eglSwapBuffers(window->Display, window->Surface)) {
        window->Surface = EGL_NO_SURFACE;
        __Fail(result, window, "terminate-current", "eglSwapBuffers worked after eglTerminate");
        (void)eglReleaseThread();
        return false;
    }
    window->Surface = EGL_NO_SURFACE;
    error = eglGetError();
    if (!eglReleaseThread()) {
        return __EglFailed(result, window, "terminate-current", "eglReleaseThread");
    }
    if (error != EGL_NOT_INITIALIZED) {
        __Fail(result, window, "terminate-current", "eglSwapBuffers left EGL error 0x%04x (%s) after eglTerminate",
               (unsigned)error, __EglErrorName(error));
        return false;
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: terminate-current: ok, the display closed after %llu ms",
                  GLES_WINDOW_PREFIX, window->Round, (unsigned long long)(GlesWindowNowMs() - started));
    return true;
}

/** Opens the display once more and makes a window, which shows its black picture. */
static bool
__StartAgainStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    uint64_t started = GlesWindowNowMs();

    if (!eglInitialize(window->Display, NULL, NULL)) {
        return __EglFailed(result, window, "start-again", "eglInitialize");
    }
    window->DisplayState = __DisplayInitialized;
    if (!__ChooseConfig(window, result, "start-again") || !__MakeWindow(window, result, "start-again")) {
        return false;
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: start-again: ok, a new window after %llu ms", GLES_WINDOW_PREFIX,
                  window->Round, (unsigned long long)(GlesWindowNowMs() - started));
    return true;
}

static bool
__EndSteps(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result,
    _In_    enum __WindowEnd         end)
{
    if (end == __WindowEndNewWindow) {
        return __NewWindowStep(window, result);
    }
    return __TerminateCurrentStep(window, result) && __StartAgainStep(window, result);
}

/////////////////////////////////////////////////////////////////////////////
// The release and the order of the steps.

/**
 * @brief Releases everything the round created. Runs after a failed step too.
 * Destroying the window gives its images back, and eglTerminate closes the
 * display session, which turns the output off.
 */
static void
__ReleaseStep(
    _InOut_ struct __Window*         window,
    _InOut_ struct GlesWindowResult* result)
{
    uint64_t started = GlesWindowNowMs();

    // The GL objects belong to the context and go with it. Nothing shares
    // them.
    if (window->Context != EGL_NO_CONTEXT) {
        if (!eglMakeCurrent(window->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
            __EglFailed(result, window, "release", "eglMakeCurrent(EGL_NO_CONTEXT)");
        }
        if (!eglDestroyContext(window->Display, window->Context)) {
            __EglFailed(result, window, "release", "eglDestroyContext");
        }
    }
    if (window->Surface != EGL_NO_SURFACE && !eglDestroySurface(window->Display, window->Surface)) {
        __EglFailed(result, window, "release", "eglDestroySurface");
    }
    if (window->DisplayState == __DisplayInitialized && !eglTerminate(window->Display)) {
        __EglFailed(result, window, "release", "eglTerminate");
    }
    GlesWindowLog(GlesWindowNotice, "%s: round %u: release: done after %llu ms", GLES_WINDOW_PREFIX, window->Round,
                  (unsigned long long)(GlesWindowNowMs() - started));
}

/** Runs the steps of a round in order until one fails. */
static void
__RunRound(
    _In_    uint32_t                 round,
    _InOut_ struct GlesWindowResult* result)
{
    const struct __RoundPlan* plan = &g_rounds[round - 1U];
    struct __Window           window;

    memset(&window, 0, sizeof(window));
    window.Round = round;
    window.Display = EGL_NO_DISPLAY;
    window.DisplayState = __DisplayNone;
    window.Context = EGL_NO_CONTEXT;
    window.Surface = EGL_NO_SURFACE;
    window.Scene.Background = plan->Background;

    if (__DisplayStep(&window, result) && __InitializeStep(&window, result) && __SyncValuesStep(&window, result) &&
        __ContextSteps(&window, result) && __CreateWindowStep(&window, result)) {
        __PaceStep(&window);
        if (__RendererStep(&window, result) && __BuildSceneStep(&window, result) &&
            __CheckFramesStep(&window, result) && __TimedFramesStep(&window, result, plan->TimedSeconds)) {
            (void)__EndSteps(&window, result, plan->End);
        }
    }
    __ReleaseStep(&window, result);
}

void
GlesWindowRun(
    _Out_ struct GlesWindowResult* result)
{
    uint32_t round;

    memset(result, 0, sizeof(*result));
    result->Verdict = GlesWindowRunning;

    GlesWindowLog(GlesWindowNotice, "%s: started, %u rounds in the window of output 0", GLES_WINDOW_PREFIX, __ROUNDS);
    for (round = 1; round <= __ROUNDS && result->Verdict == GlesWindowRunning; round++) {
        __RunRound(round, result);
    }

    // The summary is the last line, so a person or a script can stop at it.
    if (result->Verdict == GlesWindowRunning) {
        result->Verdict = GlesWindowPassed;
        GlesWindowLog(GlesWindowNotice, "%s: PASS", GLES_WINDOW_PREFIX);
    } else {
        GlesWindowLog(GlesWindowError, "%s: FAIL at round %u %s: %s", GLES_WINDOW_PREFIX, result->Round, result->Step,
                      result->Reason);
    }
}
