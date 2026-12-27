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
 * GLES compose test: the order of the test, and the measurement of a scene.
 *
 * The program opens a window that covers the screen, draws scenes like those of a compositor
 * with the canvas of the Vioarr server (core/engine/vioarr_canvas.c in the Vioarr checkout)
 * and measures them. README.md next to this file explains the numbers.
 *
 * The steps, in order. Each one that fails ends the test:
 * 1. display, context, window: an OpenGL ES 3.0 context on the window (window.c).
 * 2. refresh rate: from the display service. This step cannot fail. Without an answer the
 *    test goes on with 60 Hz.
 * 3. gl: the strings that name the driver.
 * 4. canvas: vioarr_canvas_create, which compiles its two shader programs.
 * 5. surfaces: the shared memory and the textures (surfaces.c).
 * 6. second job: the job that shows how long the unit is held (wake_job.c).
 * 7. The scenes (scene.c). Each one has up to three parts:
 *    - __WARM_UP_FRAMES frames that are not measured. The window has four images, so after
 *      them every image holds a frame of this scene and the frames are paced again.
 *    - __SCENE_FRAMES frames, whose times are measured. No glFinish is called here, as it
 *      would make the CPU wait for the GPU in every frame, which a server does not do.
 *    - For a scene with uploads __UPLOAD_SAMPLES more frames, whose uploads are measured
 *      alone.
 * 8. release: everything, also after a failure.
 */

#include <GLES3/gl3.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "glescompose.h"
#include "measure.h"

// The frames of each part of a scene. The host test builds the program with smaller numbers,
// as a software driver is slow.
#ifndef GLES_COMPOSE_SCENE_FRAMES
#define GLES_COMPOSE_SCENE_FRAMES 300U
#endif
#ifndef GLES_COMPOSE_UPLOAD_SAMPLES
#define GLES_COMPOSE_UPLOAD_SAMPLES 60U
#endif

// The images of a window (DRI2_VALI_BUFFERS in librt/mesa/src/egl/drivers/dri2/egl_dri2.h).
#define __WARM_UP_FRAMES 4U

// The refresh rate that counts when the display service does not tell it: 60 Hz.
#define __DEFAULT_REFRESH_MILLIHERTZ 60000U

// The shadow of a window, as the programs of Vioarr ask for it: the area starts 10 pixels to
// the left of the window and above it, and is 20 pixels wider and 30 pixels higher.
#define __SHADOW_OFFSET 10
#define __SHADOW_WIDTH  20
#define __SHADOW_HEIGHT 30
#define __SHADOW_RADIUS 0.0f

// The longest text taken from GL into one line.
#define __TEXT_BYTES 200

// Room for the part of a scene's line that tells about uploads and the second job.
#define __PART_BYTES 128U

/**
 * @brief Everything the scenes use.
 * RefreshMillihertz: The refresh rate of the window.
 * Canvas: NULL when it was not created.
 */
struct __Test {
    struct GlesComposeWindow  Window;
    uint32_t                  RefreshMillihertz;
    vioarr_canvas_t*          Canvas;
    struct GlesComposeSurface Surfaces[GLES_COMPOSE_SURFACES];
};

/**
 * @brief The numbers of a scene.
 * Upload: The upload calls alone.
 * Finished: The same calls together with the glFinish after each one.
 * WakeStatus, WakeLongest: The longest time between two wake-ups of the second job. Only
 *                          valid when the status is OS_EOK.
 */
struct __SceneNumbers {
    struct GlesComposeFrames Frames;
    struct GlesComposeTimes  Upload;
    struct GlesComposeTimes  Finished;
    oserr_t                  WakeStatus;
    uint64_t                 WakeLongest;
};

/////////////////////////////////////////////////////////////////////////////
// Failures.

void
GlesComposeFail(
    _InOut_ struct GlesComposeResult* result,
    _In_    const char*               step,
    _In_    const char*               format,
    ...)
{
    char    reason[GLES_COMPOSE_REASON_BYTES];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(reason, sizeof(reason), format, arguments);
    va_end(arguments);

    GlesComposeLog(GlesComposeError, "%s: %s: %s", GLES_COMPOSE_PREFIX, step, reason);
    if (result->Verdict == GlesComposeFailed) {
        return;
    }
    result->Verdict = GlesComposeFailed;
    result->Step = step;
    memcpy(result->Reason, reason, sizeof(reason));
}

/** Reads the clock for a scene. A failure is recorded in the result. */
static bool
__Now(
    _InOut_ struct GlesComposeResult* result,
    _In_    const char*               step,
    _Out_   uint64_t*                 nowOut)
{
    oserr_t status = GlesComposeNow(nowOut);

    if (status != OS_EOK) {
        GlesComposeFail(result, step, "reading the monotonic clock failed: %u", status);
        return false;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The steps before the scenes.

static void
__ReadRefresh(
    _InOut_ struct __Test* test)
{
    const char* step = NULL;
    oserr_t     status;

    status = GlesComposeReadRefresh(test->Window.Width, test->Window.Height, &test->RefreshMillihertz, &step);
    if (status != OS_EOK) {
        test->RefreshMillihertz = __DEFAULT_REFRESH_MILLIHERTZ;
        GlesComposeLog(GlesComposeWarning, "%s: refresh rate: not known, %s failed: %u, going on with %u mHz",
                       GLES_COMPOSE_PREFIX, step, status, test->RefreshMillihertz);
    }
    GlesComposeLog(GlesComposeNotice, "%s: window: %dx%d at %u mHz", GLES_COMPOSE_PREFIX, test->Window.Width,
                   test->Window.Height, test->RefreshMillihertz);
}

static bool
__LogStrings(
    _InOut_ struct GlesComposeResult* result)
{
    static const struct {
        GLenum      Name;
        const char* Label;
    } strings[] = {
        { GL_VENDOR,                   "vendor" },
        { GL_RENDERER,                 "renderer" },
        { GL_VERSION,                  "version" },
        { GL_SHADING_LANGUAGE_VERSION, "shading language" }
    };
    const GLubyte* text;
    uint32_t       i;

    for (i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
        text = glGetString(strings[i].Name);
        if (text == NULL) {
            GlesComposeFail(result, "gl", "glGetString returned no %s, GL error 0x%04x", strings[i].Label,
                            (unsigned)glGetError());
            return false;
        }
        GlesComposeLog(GlesComposeNotice, "%s: gl: %s: %.*s", GLES_COMPOSE_PREFIX, strings[i].Label, __TEXT_BYTES,
                       (const char*)text);
    }
    return true;
}

static bool
__CreateCanvas(
    _InOut_ struct __Test*            test,
    _InOut_ struct GlesComposeResult* result)
{
    test->Canvas = vioarr_canvas_create();
    if (test->Canvas == NULL) {
        GlesComposeFail(result, "canvas", "a program did not compile or link, the [vioarr_canvas] lines say which one");
        return false;
    }
    GlesComposeLog(GlesComposeNotice, "%s: canvas: ok, the texture and the shadow program compiled",
                   GLES_COMPOSE_PREFIX);
    return true;
}

static bool
__StartWakeJob(
    _InOut_ struct GlesComposeResult* result)
{
    oserr_t status = GlesComposeWakeStart();

    if (status != OS_EOK) {
        GlesComposeFail(result, "second job", "the job could not be queued: %u", status);
        return false;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// A scene.

/** Draws a frame from the bottom to the top, as the server does, and shows it. */
static bool
__ShowFrame(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene,
    _In_    uint32_t                       frame)
{
    struct GlesComposeItem items[GLES_COMPOSE_SURFACES];
    vioarr_rect_t          target;
    vioarr_rect_t          shadow;
    uint32_t               count;
    uint32_t               i;

    count = GlesComposeItems(scene, test->Window.Width, test->Window.Height, frame, items);
    vioarr_canvas_begin_frame(test->Canvas, test->Window.Width, test->Window.Height, test->Window.Width,
                              test->Window.Height);
    for (i = 0; i < count; i++) {
        target = (vioarr_rect_t) { items[i].X, items[i].Y, items[i].Width, items[i].Height };
        if (items[i].HasShadow) {
            shadow = (vioarr_rect_t) {
                target.x - __SHADOW_OFFSET, target.y - __SHADOW_OFFSET, target.width + __SHADOW_WIDTH,
                target.height + __SHADOW_HEIGHT
            };
            vioarr_canvas_draw_shadow(test->Canvas, &target, &shadow, __SHADOW_RADIUS);
        }
        vioarr_canvas_draw_texture(test->Canvas, test->Surfaces[items[i].Surface].Texture, &target, 1.0f);
    }
    if (vioarr_canvas_end_frame(test->Canvas) != 0) {
        GlesComposeFail(result, scene->Name, "the canvas reported a GL error in frame %u", frame);
        return false;
    }
    return GlesComposeWindowSwap(&test->Window, result, scene->Name);
}

/** Does the upload of a frame, if the scene has one. */
static bool
__Upload(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene,
    _In_    uint32_t                       frame)
{
    struct GlesComposeUpload upload;

    if (!GlesComposeUploadOf(scene, test->Window.Width, test->Window.Height, frame, &upload)) {
        return true;
    }
    if (GlesComposeSurfaceUpload(&test->Surfaces[upload.Surface], &upload) != 0) {
        GlesComposeFail(result, scene->Name, "the canvas reported an error for the upload of frame %u", frame);
        return false;
    }
    return true;
}

/** Gives the surface that the scene uploads its picture 0 back (see GlesComposeUploadOf). */
static bool
__ResetPicture(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene)
{
    struct GlesComposeUpload   upload;
    struct GlesComposeSurface* surface;

    if (!GlesComposeUploadOf(scene, test->Window.Width, test->Window.Height, 0, &upload)) {
        return true;
    }
    surface = &test->Surfaces[upload.Surface];
    upload = (struct GlesComposeUpload) {
        .Surface = upload.Surface,
        .Width = surface->Shape.Width,
        .Height = surface->Shape.Height
    };
    if (GlesComposeSurfaceUpload(surface, &upload) != 0) {
        GlesComposeFail(result, scene->Name, "the canvas reported an error for the first upload");
        return false;
    }
    return true;
}

/** Shows frames without a measurement. */
static bool
__WarmUp(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene)
{
    uint32_t frame;

    for (frame = 0; frame < __WARM_UP_FRAMES; frame++) {
        if (!__Upload(test, result, scene, frame) || !__ShowFrame(test, result, scene, frame)) {
            return false;
        }
    }
    return true;
}

/** Measures the time from swap to swap, and the wake-ups of the second job meanwhile. */
static bool
__MeasureFrames(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene,
    _InOut_ struct __SceneNumbers*         numbers)
{
    uint64_t now;
    oserr_t  status;
    uint32_t i;

    status = GlesComposeWakeMeasure();
    if (status != OS_EOK) {
        GlesComposeFail(result, scene->Name, "the measurement of the second job did not start: %u", status);
        return false;
    }
    if (!__Now(result, scene->Name, &now)) {
        return false;
    }
    GlesComposeFramesStart(&numbers->Frames, test->RefreshMillihertz, now);
    for (i = 0; i < GLES_COMPOSE_SCENE_FRAMES; i++) {
        if (!__Upload(test, result, scene, __WARM_UP_FRAMES + i) ||
            !__ShowFrame(test, result, scene, __WARM_UP_FRAMES + i) || !__Now(result, scene->Name, &now)) {
            return false;
        }
        GlesComposeFramesAdd(&numbers->Frames, now);
    }

    // The line of the scene says so when the second job gave no number.
    numbers->WakeStatus = GlesComposeWakeLongest(&numbers->WakeLongest);
    return true;
}

/**
 * @brief Measures the uploads of a scene alone, in frames of their own.
 *
 * The first glFinish waits until the GPU is done with the frame before, so that this wait is
 * not counted. The second one waits for work that the driver may have put off, for example a
 * copy by the GPU.
 */
static bool
__MeasureUploads(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene,
    _InOut_ struct __SceneNumbers*         numbers)
{
    uint32_t frame = __WARM_UP_FRAMES + GLES_COMPOSE_SCENE_FRAMES;
    uint64_t started;
    uint64_t returned;
    uint64_t finished;
    uint32_t i;

    if (scene->Upload == GlesComposeUploadNone) {
        return true;
    }
    for (i = 0; i < GLES_COMPOSE_UPLOAD_SAMPLES; i++, frame++) {
        glFinish();
        if (!__Now(result, scene->Name, &started) || !__Upload(test, result, scene, frame) ||
            !__Now(result, scene->Name, &returned)) {
            return false;
        }
        glFinish();
        if (!__Now(result, scene->Name, &finished)) {
            return false;
        }
        GlesComposeTimesAdd(&numbers->Upload, returned - started);
        GlesComposeTimesAdd(&numbers->Finished, finished - started);
        if (!__ShowFrame(test, result, scene, frame)) {
            return false;
        }
    }
    return true;
}

/** Writes the line of a scene. */
static void
__LogScene(
    _In_ const struct GlesComposeScene* scene,
    _In_ const struct __SceneNumbers*   numbers)
{
    const struct GlesComposeTimes* frames = &numbers->Frames.Times;
    char                           wake[__PART_BYTES];
    char                           upload[__PART_BYTES] = { 0 };

    if (numbers->WakeStatus == OS_EOK) {
        snprintf(wake, sizeof(wake), "%llu us", (unsigned long long)numbers->WakeLongest);
    } else {
        snprintf(wake, sizeof(wake), "not known (%u)", numbers->WakeStatus);
    }
    if (numbers->Upload.Count != 0) {
        snprintf(upload, sizeof(upload), ", upload average %llu us, longest %llu us, finished %llu us, longest %llu us",
                 (unsigned long long)GlesComposeTimesAverage(&numbers->Upload),
                 (unsigned long long)numbers->Upload.Longest,
                 (unsigned long long)GlesComposeTimesAverage(&numbers->Finished),
                 (unsigned long long)numbers->Finished.Longest);
    }
    GlesComposeLog(GlesComposeNotice, "%s: %s: %u frames, average %llu us, longest %llu us, %u late, job gap %s%s",
                   GLES_COMPOSE_PREFIX, scene->Name, frames->Count,
                   (unsigned long long)GlesComposeTimesAverage(frames), (unsigned long long)frames->Longest,
                   numbers->Frames.Late, wake, upload);
}

static bool
__RunScene(
    _InOut_ struct __Test*                 test,
    _InOut_ struct GlesComposeResult*      result,
    _In_    const struct GlesComposeScene* scene)
{
    struct __SceneNumbers numbers = { .WakeStatus = OS_ENOENT };

    if (!__ResetPicture(test, result, scene) || !__WarmUp(test, result, scene) ||
        !__MeasureFrames(test, result, scene, &numbers) || !__MeasureUploads(test, result, scene, &numbers)) {
        return false;
    }
    __LogScene(scene, &numbers);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The order of the test.

/** Releases what the test made. The GL objects go before the context they belong to. */
static void
__Release(
    _InOut_ struct __Test*            test,
    _InOut_ struct GlesComposeResult* result)
{
    GlesComposeWakeStop();
    if (test->Canvas != NULL) {
        GlesComposeSurfacesDestroy(test->Canvas, test->Surfaces, result);
        vioarr_canvas_destroy(test->Canvas);
        test->Canvas = NULL;
    }
    GlesComposeWindowClose(&test->Window, result);
}

static void
__RunTest(
    _InOut_ struct __Test*            test,
    _InOut_ struct GlesComposeResult* result)
{
    uint32_t i;

    if (!GlesComposeWindowOpen(&test->Window, result)) {
        return;
    }
    __ReadRefresh(test);
    if (!__LogStrings(result) || !__CreateCanvas(test, result) ||
        !GlesComposeSurfacesCreate(test->Canvas, test->Window.Width, test->Window.Height, test->Surfaces, result) ||
        !__StartWakeJob(result)) {
        return;
    }
    for (i = 0; i < GLES_COMPOSE_SCENES; i++) {
        if (!__RunScene(test, result, &g_glesComposeScenes[i])) {
            return;
        }
    }
}

void
GlesComposeRun(
    _Out_ struct GlesComposeResult* result)
{
    // The surfaces make this too large for the small stack that a caller may have.
    static struct __Test test;

    memset(result, 0, sizeof(*result));
    memset(&test, 0, sizeof(test));
    result->Verdict = GlesComposeRunning;

    GlesComposeLog(GlesComposeNotice, "%s: started, %u scenes in the window of output 0", GLES_COMPOSE_PREFIX,
                   GLES_COMPOSE_SCENES);
    __RunTest(&test, result);
    __Release(&test, result);

    // The summary is the last line, so a person or a script can stop at it.
    if (result->Verdict == GlesComposeRunning) {
        result->Verdict = GlesComposePassed;
        GlesComposeLog(GlesComposeNotice, "%s: PASS", GLES_COMPOSE_PREFIX);
    } else {
        GlesComposeLog(GlesComposeError, "%s: FAIL at %s: %s", GLES_COMPOSE_PREFIX, result->Step, result->Reason);
    }
}
