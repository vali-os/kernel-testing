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
 * What the GLES compose test (testing/target/glescompose) needs on a Linux host, for
 * testing/glescompose_test.py:
 * - Stand-ins for the shared memory calls of Vali. The memory comes from the heap, so
 *   AddressSanitizer sees an upload that reads outside of it.
 * - A model of the clock and of the execution unit. The time only moves by the costs that
 *   the runner sets (MODEL_*_US), so every number in the log is the same on each host,
 *   however busy it is. Drawing, an upload and a glFinish hold the unit for their time. A
 *   swap waits, and the second job runs whenever its sleep ends in that wait. The second job
 *   is a thread, but only one of the two threads runs at a time, as on Vali.
 * - A check of the picture. The linker sends the calls of the canvas and some GL calls here
 *   first (--wrap). In the last frame of each scene the pixels are read back and compared
 *   with a picture that this file puts together itself, from the pixels of every upload.
 * - A check that glFinish is only called while uploads are measured alone.
 * - One fault for each run. GLESCOMPOSE_FAULT names it, and GLESCOMPOSE_FAULT_SCENE the scene
 *   it happens in.
 *
 * EGL and OpenGL ES are the host's own. testing/gleswindow_real_gl.c gives the program a
 * pbuffer in place of the window.
 *
 * GLESCOMPOSE_PICTURES names a directory that gets the last frame of each scene as a PPM
 * image, for a person to look at.
 *
 * A failed check writes a line that starts with "host: ". The runner looks for it.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <errno.h>
#include <os/shm.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "glescompose.h"

#define __WARM_UP_FRAMES 4U

// The shadow area around a window that the program asks for.
#define __SHADOW_OFFSET 10
#define __SHADOW_WIDTH  20
#define __SHADOW_HEIGHT 30

// The distance between two checked pixels, and the difference a channel may have because of
// the rounding of the driver.
#define __CHECK_STEP 7
#define __ROUNDING   2

// The frame of the measured ones whose swap takes MODEL_SLOW_US longer.
#define __SLOW_FRAME (__WARM_UP_FRAMES + 3U)

/** The second job. */
enum __JobState {
    __JobNone,
    __JobSleeping,
    __JobEnded
};

/** Whose turn it is to run. */
enum __Turn {
    __TurnTest,
    __TurnJob
};

/** A texture of the program with a copy of its pixels. */
struct __Mirror {
    vioarr_texture_t* Texture;
    uint32_t*         Pixels;
    int               Width;
    int               Height;
};

/** A colour with the shadows left out, and whether a shadow may lie on it. */
struct __Expected {
    uint32_t Color;
    bool     HasShadow;
};

static struct __Mirror g_mirrors[GLES_COMPOSE_SURFACES];
static uint32_t        g_mirrorCount;
static uint32_t        g_scene;
static uint32_t        g_frame;
static uint32_t        g_uploads;
static bool            g_repeatsPixels;
static uint32_t        g_finishes;
static bool            g_swapFinishes;
static int             g_memoryCount;
static uint64_t        g_swapUs;
static bool            g_swapHoldsUnit;

// The model. The turn changes hands under g_turnLock. The thread that has the turn is the
// only one that runs, so the rest needs no lock.
static pthread_mutex_t    g_turnLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     g_turnChanged = PTHREAD_COND_INITIALIZER;
static enum __Turn        g_turn = __TurnTest;
static uint64_t           g_nowUs;
static enum __JobState    g_jobState = __JobNone;
static uint64_t           g_jobDueUs;
static bool               g_cancelled;
static struct usched_mtx* g_knownMutex;
static bool               g_isLocked;

vioarr_canvas_t* __real_vioarr_canvas_create(void);
int __real_vioarr_canvas_end_frame(vioarr_canvas_t* canvas);
vioarr_texture_t* __real_vioarr_texture_create(vioarr_canvas_t* canvas, int width, int height,
    enum wm_pixel_format format, unsigned int flags);
int __real_vioarr_texture_update(vioarr_texture_t* texture, const vioarr_rect_t* rectangle, const void* pixels,
    int stride);
void __real_vioarr_texture_destroy(vioarr_canvas_t* canvas, vioarr_texture_t* texture);
void __real_glFinish(void);
EGLBoolean __real_eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor);
EGLBoolean __real_eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint name, EGLint* value);

static void
__Problem(const char* text)
{
    printf("host: scene %u, frame %u: %s\n", g_scene, g_frame, text);
    fflush(stdout);
}

/** True when this run has the fault. */
static bool
__HasFault(const char* name)
{
    const char* fault = getenv("GLESCOMPOSE_FAULT");
    return fault != NULL && strcmp(fault, name) == 0;
}

/** True when this run has the fault, and the program is in the scene of the fault. */
static bool
__HasFaultNow(const char* name)
{
    const char* scene = getenv("GLESCOMPOSE_FAULT_SCENE");
    return __HasFault(name) && g_mirrorCount == GLES_COMPOSE_SURFACES && g_scene < GLES_COMPOSE_SCENES &&
           scene != NULL && strcmp(scene, g_glesComposeScenes[g_scene].Name) == 0;
}

/////////////////////////////////////////////////////////////////////////////
// Shared memory. The program must not use what the real calls would not give it.

oserr_t
SHMCreate(
    SHM_t*      shm,
    OSHandle_t* handleOut)
{
    static uuid_t nextId = 100;
    SHMHandle_t*  handle;

    if (shm->Size == 0 || shm->Flags != SHM_COMMIT || shm->Access != (SHM_ACCESS_READ | SHM_ACCESS_WRITE)) {
        return OS_EINVALPARAMS;
    }
    if (__HasFault("memory") && g_memoryCount == 5) {
        return OS_EOOM;
    }
    handle = calloc(1, sizeof(SHMHandle_t));
    if (handle == NULL) {
        return OS_EOOM;
    }
    // The memory of a new buffer holds anything, as SHM_CLEAN was not asked for.
    handle->Buffer = malloc(shm->Size);
    if (handle->Buffer == NULL) {
        free(handle);
        return OS_EOOM;
    }
    memset(handle->Buffer, 0xA5, shm->Size);
    handle->ID = nextId++;
    handle->Length = shm->Size;
    *handleOut = (OSHandle_t) { .ID = handle->ID, .Type = OSHANDLE_SHM, .Payload = handle };
    g_memoryCount++;
    return OS_EOK;
}

void*
SHMBuffer(
    OSHandle_t* handle)
{
    return ((SHMHandle_t*)handle->Payload)->Buffer;
}

oserr_t
SHMRelease(
    OSHandle_t* handle)
{
    if (handle->Type != OSHANDLE_SHM || handle->Payload == NULL) {
        return OS_EINVALPARAMS;
    }
    if (__HasFault("release")) {
        return OS_EBUSY;
    }
    free(((SHMHandle_t*)handle->Payload)->Buffer);
    free(handle->Payload);
    memset(handle, 0, sizeof(*handle));
    g_memoryCount--;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The clock and the execution unit. The program has one second job and one mutex.

oserr_t
GlesComposeNow(
    uint64_t* microsecondsOut)
{
    if (__HasFaultNow("clock")) {
        return OS_ENOTSUPPORTED;
    }
    *microsecondsOut = g_nowUs;
    return OS_EOK;
}

/** Gives the turn to the other thread and waits until it comes back. */
static void
__PassTurn(enum __Turn other, enum __Turn own)
{
    pthread_mutex_lock(&g_turnLock);
    g_turn = other;
    pthread_cond_broadcast(&g_turnChanged);
    while (g_turn != own) {
        pthread_cond_wait(&g_turnChanged, &g_turnLock);
    }
    pthread_mutex_unlock(&g_turnLock);
}

/** Work of the processor. The second job cannot run meanwhile. */
static void
__HoldUnit(uint64_t microseconds)
{
    g_nowUs += microseconds;
}

/** A wait of the program. The second job runs each time its sleep has ended. */
static void
__GiveUnit(uint64_t microseconds)
{
    uint64_t end = g_nowUs + microseconds;

    while (g_jobState == __JobSleeping && g_jobDueUs <= end) {
        if (g_jobDueUs > g_nowUs) {
            g_nowUs = g_jobDueUs;
        }
        __PassTurn(__TurnJob, __TurnTest);
    }
    g_nowUs = end;
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    (void)type;
    g_knownMutex = mutex;
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    if (mutex != g_knownMutex) {
        __Problem("a mutex was locked before its initialization");
    }
    if (g_isLocked) {
        // No exit handler runs, as one of them waits for the second job.
        __Problem("a job waited or ended with the mutex held");
        _exit(2);
    }
    g_isLocked = true;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
    g_isLocked = false;
}

static void*
__JobThread(void* argument)
{
    pthread_mutex_lock(&g_turnLock);
    while (g_turn != __TurnJob) {
        pthread_cond_wait(&g_turnChanged, &g_turnLock);
    }
    pthread_mutex_unlock(&g_turnLock);

    ((usched_task_fn)argument)(NULL, &g_cancelled);

    pthread_mutex_lock(&g_turnLock);
    g_jobState = __JobEnded;
    g_turn = __TurnTest;
    pthread_cond_broadcast(&g_turnChanged);
    pthread_mutex_unlock(&g_turnLock);
    return NULL;
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    pthread_t thread;

    (void)argument;
    if (__HasFault("job") || pthread_create(&thread, NULL, __JobThread, (void*)entry) != 0) {
        return UUID_INVALID;
    }
    pthread_detach(thread);

    // A new job runs as soon as the unit is free.
    g_jobState = __JobSleeping;
    g_jobDueUs = g_nowUs;
    return 7;
}

int
usched_job_cancel(uuid_t jobID)
{
    if (jobID != 7 || g_jobState == __JobEnded) {
        errno = ENOENT;
        return -1;
    }
    g_cancelled = true;
    return 0;
}

bool
usched_is_cancelled(const void* cancellationToken)
{
    return *(const bool*)cancellationToken;
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    if (__HasFault("sleep")) {
        errno = EIO;
        return -1;
    }
    g_jobDueUs = g_nowUs + microseconds;
    __PassTurn(__TurnTest, __TurnJob);
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// The picture.

static uint32_t
__Blend(uint32_t below, uint32_t above)
{
    uint32_t alpha = above >> 24;
    uint32_t color = 0;
    int      shift;

    for (shift = 0; shift < 24; shift += 8) {
        color |= ((((above >> shift) & 0xFFU) * alpha + ((below >> shift) & 0xFFU) * (255U - alpha) + 127U) / 255U)
                 << shift;
    }
    return color;
}

/** Puts one pixel of the screen together, from the bottom to the top. */
static struct __Expected
__Compose(const struct GlesComposeItem* items, uint32_t count, int x, int y)
{
    struct __Expected expected = { 0 };
    uint32_t          pixel;
    uint32_t          i;

    for (i = 0; i < count; i++) {
        const struct GlesComposeItem* item = &items[i];
        int                           insideX = x - item->X;
        int                           insideY = y - item->Y;

        if (insideX >= 0 && insideY >= 0 && insideX < item->Width && insideY < item->Height) {
            pixel = g_mirrors[item->Surface].Pixels[(size_t)insideY * (size_t)item->Width + (size_t)insideX];
            expected.Color = __Blend(expected.Color, pixel);
            expected.HasShadow = expected.HasShadow && pixel >> 24 != 0xFFU;
        } else if (item->HasShadow && insideX >= -__SHADOW_OFFSET && insideY >= -__SHADOW_OFFSET &&
                   insideX < item->Width + __SHADOW_WIDTH - __SHADOW_OFFSET &&
                   insideY < item->Height + __SHADOW_HEIGHT - __SHADOW_OFFSET) {
            expected.HasShadow = true;
        }
    }
    return expected;
}

/** Compares a channel. A shadow can only make it darker. */
static bool
__IsClose(int drawn, int expected, bool hasShadow)
{
    return drawn <= expected + __ROUNDING && (hasShadow || drawn >= expected - __ROUNDING);
}

static void
__WritePicture(const uint8_t* pixels, int width, int height)
{
    const char* directory = getenv("GLESCOMPOSE_PICTURES");
    char        path[1024];
    FILE*       file;
    int         x;
    int         y;

    if (directory == NULL) {
        return;
    }
    snprintf(path, sizeof(path), "%s/%s.ppm", directory, g_glesComposeScenes[g_scene].Name);
    file = fopen(path, "wb");
    if (file == NULL) {
        __Problem("the picture could not be written");
        return;
    }
    fprintf(file, "P6\n%d %d\n255\n", width, height);
    for (y = height - 1; y >= 0; y--) {
        for (x = 0; x < width; x++) {
            fwrite(&pixels[((size_t)y * (size_t)width + (size_t)x) * 4U], 1, 3, file);
        }
    }
    fclose(file);
}

static void
__CheckPicture(void)
{
    struct GlesComposeItem items[GLES_COMPOSE_SURFACES];
    int                    width = g_mirrors[GLES_COMPOSE_BACKGROUND].Width;
    int                    height = g_mirrors[GLES_COMPOSE_BACKGROUND].Height;
    uint8_t*               pixels = malloc((size_t)width * (size_t)height * 4U);
    uint32_t               count;
    uint32_t               darker = 0;
    int                    x;
    int                    y;

    if (pixels == NULL) {
        __Problem("no memory for the picture");
        return;
    }
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    __WritePicture(pixels, width, height);
    count = GlesComposeItems(&g_glesComposeScenes[g_scene], width, height, g_frame, items);
    for (y = 0; y < height; y += __CHECK_STEP) {
        for (x = 0; x < width; x += __CHECK_STEP) {
            // The first row that OpenGL returns is the bottom of the picture.
            const uint8_t*    drawn = &pixels[((size_t)(height - 1 - y) * (size_t)width + (size_t)x) * 4U];
            struct __Expected expected = __Compose(items, count, x, y);
            int               red = (int)(expected.Color >> 16 & 0xFFU);
            int               green = (int)(expected.Color >> 8 & 0xFFU);
            int               blue = (int)(expected.Color & 0xFFU);

            if (!__IsClose(drawn[0], red, expected.HasShadow) || !__IsClose(drawn[1], green, expected.HasShadow) ||
                !__IsClose(drawn[2], blue, expected.HasShadow)) {
                printf("host: %s: pixel (%d,%d) is %02x%02x%02x, expected %06x%s\n", g_glesComposeScenes[g_scene].Name,
                       x, y, drawn[0], drawn[1], drawn[2], expected.Color, expected.HasShadow ? " or darker" : "");
                free(pixels);
                return;
            }
            darker += expected.HasShadow && drawn[2] + __ROUNDING < blue;
        }
    }
    if (count > 1U && darker == 0) {
        __Problem("no window has a shadow");
    }
    free(pixels);
}

/////////////////////////////////////////////////////////////////////////////
// The calls of the program that come here first.

/** The frames of the scene, and those of its first two parts. */
static uint32_t
__TimedFrames(void)
{
    return __WARM_UP_FRAMES + GLES_COMPOSE_SCENE_FRAMES;
}

static uint32_t
__SceneFrames(void)
{
    return __TimedFrames() +
           (g_glesComposeScenes[g_scene].Upload != GlesComposeUploadNone ? GLES_COMPOSE_UPLOAD_SAMPLES : 0U);
}

vioarr_canvas_t*
__wrap_vioarr_canvas_create(void)
{
    return __HasFault("canvas") ? NULL : __real_vioarr_canvas_create();
}

vioarr_texture_t*
__wrap_vioarr_texture_create(vioarr_canvas_t* canvas, int width, int height, enum wm_pixel_format format,
    unsigned int flags)
{
    struct __Mirror* mirror = &g_mirrors[g_mirrorCount];

    // The canvas refuses a format it does not know.
    if (__HasFault("texture") && g_mirrorCount == 3U) {
        format = (enum wm_pixel_format)0x7777;
    }
    mirror->Texture = __real_vioarr_texture_create(canvas, width, height, format, flags);
    if (mirror->Texture == NULL) {
        return NULL;
    }
    mirror->Width = width;
    mirror->Height = height;
    mirror->Pixels = calloc((size_t)width * (size_t)height, sizeof(uint32_t));
    if (mirror->Pixels == NULL) {
        __Problem("no memory for the copy of a texture");
        exit(2);
    }
    g_mirrorCount++;
    return mirror->Texture;
}

void
__wrap_vioarr_texture_destroy(vioarr_canvas_t* canvas, vioarr_texture_t* texture)
{
    uint32_t i;

    for (i = 0; i < g_mirrorCount; i++) {
        if (texture != NULL && g_mirrors[i].Texture == texture) {
            free(g_mirrors[i].Pixels);
            g_mirrors[i].Texture = NULL;
        }
    }
    __real_vioarr_texture_destroy(canvas, texture);
}

int
__wrap_vioarr_texture_update(vioarr_texture_t* texture, const vioarr_rect_t* rectangle, const void* pixels, int stride)
{
    struct __Mirror* mirror = g_mirrors;
    const uint32_t*  source;
    uint32_t*        shown;
    int              row;
    int              column;

    // The canvas refuses a stride that is no whole number of pixels.
    if (__HasFaultNow("upload") || (__HasFault("first-upload") && g_mirrorCount == 2U)) {
        stride = 6;
    }
    if (__real_vioarr_texture_update(texture, rectangle, pixels, stride) != 0) {
        return -1;
    }
    __HoldUnit(MODEL_UPLOAD_US(rectangle->height));
    while (mirror->Texture != texture) {
        mirror++;
    }
    g_repeatsPixels = false;
    for (row = rectangle->y; row < rectangle->y + rectangle->height; row++) {
        source = (const uint32_t*)((const uint8_t*)pixels + (size_t)row * (size_t)stride) + rectangle->x;
        shown = &mirror->Pixels[(size_t)row * (size_t)mirror->Width + (size_t)rectangle->x];
        for (column = 0; column < rectangle->width; column++) {
            g_repeatsPixels |= shown[column] == source[column];
            shown[column] = source[column];
        }
    }
    g_uploads++;
    return 0;
}

/** The time that the swap of the current frame takes. */
static uint64_t
__SwapTime(void)
{
    // The program does not measure these frames. Their long swaps show when it does.
    if (g_frame < __WARM_UP_FRAMES || g_frame >= __TimedFrames()) {
        return MODEL_SWAP_US + MODEL_UNMEASURED_US;
    }
    return MODEL_SWAP_US + (g_frame == __SLOW_FRAME ? MODEL_SLOW_US : 0U);
}

/**
 * Ends a frame. The frames are counted here, so this function knows the scene.
 */
int
__wrap_vioarr_canvas_end_frame(vioarr_canvas_t* canvas)
{
    static uint32_t sceneUploads;
    int             status;

    if (g_scene >= GLES_COMPOSE_SCENES) {
        __Problem("a frame after the last scene");
        return -1;
    }
    if (g_frame == 0) {
        // The uploads of the scene before are not counted here. The first frame of a scene
        // with uploads comes after the reset of its surface and one upload.
        sceneUploads = g_glesComposeScenes[g_scene].Upload != GlesComposeUploadNone ? 2U : 0U;
        if (g_uploads != sceneUploads + (g_scene == 0 ? GLES_COMPOSE_SURFACES : 0U)) {
            __Problem("the uploads before the first frame are not those of the scene");
        }
    } else if (g_uploads != (sceneUploads != 0 ? 1U : 0U)) {
        __Problem("the uploads of a frame are not those of the scene");
    }
    g_uploads = 0;
    if (sceneUploads != 0 && g_repeatsPixels) {
        __Problem("an upload brought pixels that were shown already");
    }
    if (g_finishes != (g_frame < __TimedFrames() ? 0U : 2U)) {
        __Problem("glFinish is not where it belongs");
    }
    g_finishes = 0;

    if (__HasFaultNow("gl-error")) {
        glEnable(GL_TEXTURE_2D);
    }
    __HoldUnit(MODEL_DRAW_US);
    if (g_frame == __WARM_UP_FRAMES && __HasFaultNow("hold")) {
        __HoldUnit(MODEL_HOLD_US);
    }
    g_swapUs = __SwapTime();
    g_swapHoldsUnit = __HasFaultNow("busy-swap");
    status = __real_vioarr_canvas_end_frame(canvas);
    if (__HasFaultNow("swap") && g_frame == __WARM_UP_FRAMES + 1U) {
        // EGL refuses to show a picture on a display that was terminated.
        eglTerminate(eglGetCurrentDisplay());
    }
    g_swapFinishes = true;
    g_frame++;
    if (g_frame == __SceneFrames()) {
        g_frame--;
        __CheckPicture();
        g_frame = 0;
        g_scene++;
    }
    return status;
}

void
__wrap_glFinish(void)
{
    // gleswindow_real_gl.c calls it once in every swap, which comes after the end of a frame.
    // So this is where the time of the swap passes.
    if (!g_swapFinishes) {
        g_finishes++;
        __HoldUnit(MODEL_FINISH_US);
    } else if (g_swapHoldsUnit) {
        g_swapFinishes = false;
        __HoldUnit(g_swapUs);
    } else {
        g_swapFinishes = false;
        __GiveUnit(g_swapUs);
    }
    __real_glFinish();
}

EGLBoolean
__wrap_eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor)
{
    static uint32_t tries;

    tries++;
    if ((__HasFault("late-driver") && tries <= 2U) || __HasFault("no-driver")) {
        return EGL_FALSE;
    }
    return __real_eglInitialize(display, major, minor);
}

EGLBoolean
__wrap_eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint name, EGLint* value)
{
    if (__HasFault("small-window")) {
        *value = name == EGL_WIDTH ? 640 : 480;
        return EGL_TRUE;
    }
    return __real_eglQuerySurface(display, surface, name, value);
}

/////////////////////////////////////////////////////////////////////////////
// The end of the program.

static void
__CheckEnd(void)
{
    const char* fault = getenv("GLESCOMPOSE_FAULT");
    uint32_t    i;

    // The program asked the second job to end. The job does so after its current sleep.
    if (g_jobState == __JobSleeping) {
        __PassTurn(__TurnJob, __TurnTest);
        if (g_jobState != __JobEnded) {
            __Problem("the second job goes on after the test");
        }
    }
    if (g_memoryCount != 0 && !__HasFault("release")) {
        __Problem("shared memory is left");
    }
    for (i = 0; i < g_mirrorCount; i++) {
        if (g_mirrors[i].Texture != NULL) {
            __Problem("a texture is left");
            break;
        }
    }
    if (fault == NULL && g_scene != GLES_COMPOSE_SCENES) {
        __Problem("not every scene ran");
    }
}

__attribute__((constructor)) static void
__AtStart(void)
{
    atexit(__CheckEnd);
}
