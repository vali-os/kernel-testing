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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Runs the draw job of the Vioarr server on a Linux host, for engine_test.py.
 *
 * The engine (vioarr_engine_vali.c), the renderer, the window list and the regions are the real
 * files. This file stands in for the screen, the canvas, the surfaces and the jobs of Vali:
 *
 * - A job is a thread. It is refused with less stack than the draw path needs.
 * - The clock does not move. A wait with a time limit ends at once with a timeout, unless a case
 *   lets something happen in it. So no result depends on how busy the host is.
 * - The screen, the canvas and the surfaces may only be used by the draw job, as they belong to
 *   the GL context. A show with a lock held is a failure.
 *
 * The engine starts once in a process, so each case is a run of its own. The name of the case is
 * the only argument. A failed check ends the run at once, also on the draw job.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

#include <list.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include "vioarr_canvas.h"
#include "vioarr_engine.h"
#include "vioarr_frame.h"
#include "vioarr_manager.h"
#include "vioarr_region.h"
#include "vioarr_renderer.h"
#include "vioarr_screen.h"
#include "vioarr_state.h"
#include "vioarr_uploads.h"
#include "vioarr_surface.h"

#define CHECK(condition) __Check((condition), #condition, __LINE__)

#define LEAST_STACK_BYTES (8U * 1024U * 1024U)
#define JOB_ID            4711U
#define SCREEN_WIDTH      640
#define SCREEN_HEIGHT     480
#define LARGEST_PICTURE   8192

// 50 Hz, which no code can have as a constant by chance. A refresh takes 20 ms.
#define REFRESH_MILLIHERTZ 50000U
#define REFRESH_US         20000U

// How many failed shows in a row the engine accepts.
#define FAILURE_LIMIT 10U

// More than any case draws.
#define MOST_DRAWS 64U

// The state lock and the lock of the renderer.
#define MOST_LOCKS 2

struct vioarr_canvas {
    int Unused;
};

struct vioarr_screen {
    vioarr_renderer_t* Renderer;
    vioarr_region_t*   Region;
};

struct vioarr_surface {
    int       Freed;
    int       Hidden;
    element_t Element;
};

// What the draw job has done last for a frame. The show ends it.
enum FrameStep {
    FRAME_ENDED,
    FRAME_COLLECTED,
    FRAME_UPLOADED,
    FRAME_RELEASED
};

typedef void (*Hook_t)(void);

static const char* g_caseName;

// The one lock and the one condition of the engine. The host lock also guards the members
// below it.
static pthread_mutex_t    g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     g_changed = PTHREAD_COND_INITIALIZER;
static struct usched_mtx* g_engineLock;
static struct usched_cnd* g_engineChanged;
static unsigned int       g_notifies;
static unsigned int       g_idleWaits; // how often the draw job began to wait for a request
static int                g_drawJobEnded;
static unsigned int       g_otherWaits; // how often another thread began to wait, or its wait returned

static __thread int       g_isDrawJob;
static __thread int       g_holdsEngineLock;
static __thread int       g_locksHeld;
static __thread mtx_t*    g_locks[MOST_LOCKS]; // in the order in which they were taken

static pthread_t          g_job;
static unsigned int       g_jobsQueued;
static unsigned int       g_jobsJoined;
static int                g_jobFails;

static struct timespec    g_deadline;
static unsigned int       g_pauses;
static int                g_clockFails;
static unsigned int       g_timedWaits;

// These are only used by the draw job, or while it waits or has ended.
static struct vioarr_canvas g_canvas;
static struct vioarr_screen g_screen;
static int                  g_canvasAlive;
static int                  g_screenAlive;
static int                  g_screenFails;
static unsigned int         g_draws;
static unsigned int         g_shows;
static unsigned int         g_allowedShows;
static unsigned int         g_surfaceDraws;
static unsigned int         g_surfaceEnds[VIOARR_SHOW_LOST + 1]; // by what the screen said
static enum FrameStep       g_frameStep;
static enum vioarr_show_result g_lastShow;
static vioarr_surface_t*    g_drawOrder[MOST_DRAWS];
static unsigned int         g_failShows;
static int                  g_loseScreen;
static char                 g_log[8192];

// What a case lets happen in a call of the draw job. A hook runs once.
static Hook_t g_onCreate;
static Hook_t g_onDraw;
static Hook_t g_onShow;
static Hook_t g_onPause;

static Hook_t g_onDestroy;
static Hook_t g_onSurface; // when a surface is drawn

static pthread_t                 g_syncer;
static int                       g_syncResult;
static int                       g_syncEnded;
static pthread_t                 g_stopper;
static enum vioarr_engine_result g_stopResult;

static void
__Fail(const char* format, ...)
{
    va_list arguments;

    printf("FAIL %s: ", g_caseName);
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
    fflush(stdout);
    _Exit(1);
}

static void
__Check(int condition, const char* text, int line)
{
    if (!condition) {
        __Fail("line %i: %s", line, text);
    }
}

static void
__RequireDrawJob(const char* call)
{
    if (!g_isDrawJob) {
        __Fail("%s was not called by the draw job", call);
    }
}

static void
__RunHook(Hook_t* hook)
{
    Hook_t call = *hook;

    *hook = NULL;
    if (call != NULL) {
        call();
    }
}

// ---------------------------------------------------------------------------------------------
// The log of the engine. engine_test.py renames fprintf in that file.

int
engine_log(FILE* stream, const char* format, ...)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    va_list                arguments;
    size_t                 length;

    (void)stream;
    pthread_mutex_lock(&lock);
    length = strlen(g_log);
    va_start(arguments, format);
    vsnprintf(&g_log[length], sizeof(g_log) - length, format, arguments);
    va_end(arguments);
    pthread_mutex_unlock(&lock);
    return 0;
}

static unsigned int
__CountInLog(const char* text)
{
    unsigned int count = 0;

    for (const char* at = g_log; (at = strstr(at, text)) != NULL; at++) {
        count++;
    }
    return count;
}

// ---------------------------------------------------------------------------------------------
// The jobs of Vali

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    if (g_holdsEngineLock) {
        __Fail("the engine takes its lock twice");
    }
    pthread_mutex_lock(&g_lock);
    if (g_engineLock == NULL) {
        g_engineLock = mutex;
    }
    CHECK(g_engineLock == mutex);
    g_holdsEngineLock = 1;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(g_holdsEngineLock && g_engineLock == mutex);
    g_holdsEngineLock = 0;
    pthread_mutex_unlock(&g_lock);
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    CHECK(g_holdsEngineLock);
    CHECK(g_engineChanged == NULL || g_engineChanged == condition);
    g_engineChanged = condition;
    g_notifies++;
    pthread_cond_broadcast(&g_changed);
}

/**
 * A wait with a limit. The time only moves here, to the limit. A case can let something happen
 * first. The wait then ends as signalled if the condition was, and the engine must wait again.
 */
static int
__TimedWait(const struct timespec* until)
{
    unsigned int notifies = g_notifies;

    CHECK(until->tv_sec == g_deadline.tv_sec && until->tv_nsec == g_deadline.tv_nsec);
    g_timedWaits++;
    if (g_onPause != NULL) {
        g_holdsEngineLock = 0;
        pthread_mutex_unlock(&g_lock);
        __RunHook(&g_onPause);
        pthread_mutex_lock(&g_lock);
        g_holdsEngineLock = 1;
        if (g_notifies != notifies) {
            return 0;
        }
    }
    errno = ETIME;
    return -1;
}

int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    unsigned int notifies = g_notifies;

    CHECK(g_holdsEngineLock && g_engineLock == mutex);
    CHECK(g_engineChanged == NULL || g_engineChanged == condition);
    if (until != NULL) {
        return __TimedWait(until);
    }

    g_holdsEngineLock = 0;
    if (g_isDrawJob) {
        g_idleWaits++;
    }
    else {
        g_otherWaits++;
    }
    pthread_cond_broadcast(&g_changed);
    while (g_notifies == notifies) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    g_holdsEngineLock = 1;
    return 0;
}

int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    CHECK(microseconds == REFRESH_US);
    if (g_clockFails) {
        *until = (struct timespec) { 0, 0 };
        errno  = EINVAL;
        return -1;
    }

    // every pause gets another deadline
    pthread_mutex_lock(&g_lock);
    g_pauses++;
    g_deadline.tv_sec  = 100 + (time_t)g_pauses;
    g_deadline.tv_nsec = (long)microseconds * 1000L;
    *until = g_deadline;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void
usched_job_parameters_init(struct usched_job_parameters* parameters)
{
    memset(parameters, 0, sizeof(*parameters));
    parameters->stack_size = 16U * 1024U;
}

static void*
__JobThread(void* argument)
{
    g_isDrawJob = 1;
    ((usched_task_fn)argument)(NULL, NULL);

    // what is left now can not be freed by anyone
    CHECK(!g_canvasAlive && !g_screenAlive);
    CHECK(!g_holdsEngineLock && g_locksHeld == 0);

    pthread_mutex_lock(&g_lock);
    g_drawJobEnded = 1;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

uuid_t
usched_job_queue3(usched_task_fn entry, void* argument, struct usched_job_parameters* parameters)
{
    (void)argument;
    CHECK(!parameters->detached);
    if (g_jobFails || parameters->stack_size < LEAST_STACK_BYTES) {
        return UUID_INVALID;
    }
    g_jobsQueued++;
    CHECK(g_jobsQueued == 1);
    CHECK(pthread_create(&g_job, NULL, __JobThread, (void*)entry) == 0);
    return JOB_ID;
}

int
usched_job_join(uuid_t job, int* exitCode)
{
    (void)exitCode;
    CHECK(job == JOB_ID);
    CHECK(!g_holdsEngineLock);

    pthread_mutex_lock(&g_lock);
    g_jobsJoined++;
    CHECK(g_jobsJoined == 1);
    pthread_mutex_unlock(&g_lock);
    CHECK(pthread_join(g_job, NULL) == 0);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// The state lock and the lock of the renderer. engine_test.py renames mtx_lock and
// mtx_unlock in those files.

int
tracked_lock(mtx_t* mutex)
{
    int status;

    // this would wait for itself
    for (int i = 0; i < g_locksHeld; i++) {
        if (g_locks[i] == mutex) {
            __Fail("a lock is taken twice");
        }
    }
    CHECK(g_locksHeld < MOST_LOCKS);

    // ThreadSanitizer knows the locks of pthread and not those of C11. They are the same in glibc.
    status = pthread_mutex_lock((pthread_mutex_t*)mutex);
    g_locks[g_locksHeld++] = mutex;
    return status == 0 ? thrd_success : thrd_error;
}

int
tracked_unlock(mtx_t* mutex)
{
    g_locksHeld--;
    return pthread_mutex_unlock((pthread_mutex_t*)mutex) == 0 ? thrd_success : thrd_error;
}

// ---------------------------------------------------------------------------------------------
// The canvas, the surfaces and the screen

vioarr_canvas_t*
vioarr_canvas_create(void)
{
    __RequireDrawJob("vioarr_canvas_create");
    CHECK(!g_canvasAlive);
    g_canvasAlive = 1;
    return &g_canvas;
}

int
vioarr_canvas_largest_texture(vioarr_canvas_t* canvas)
{
    __RequireDrawJob("vioarr_canvas_largest_texture");
    CHECK(canvas == &g_canvas && g_canvasAlive);
    return LARGEST_PICTURE;
}

void
vioarr_canvas_destroy(vioarr_canvas_t* canvas)
{
    __RequireDrawJob("vioarr_canvas_destroy");
    CHECK(canvas == &g_canvas && g_canvasAlive);
    g_canvasAlive = 0;
}

void
vioarr_canvas_begin_frame(vioarr_canvas_t* canvas, int framebufferWidth, int framebufferHeight, int screenWidth,
    int screenHeight)
{
    __RequireDrawJob("vioarr_canvas_begin_frame");
    CHECK(canvas == &g_canvas && g_canvasAlive);
    CHECK(framebufferWidth == SCREEN_WIDTH && framebufferHeight == SCREEN_HEIGHT);
    CHECK(screenWidth == SCREEN_WIDTH && screenHeight == SCREEN_HEIGHT);
    g_draws++;
    __RunHook(&g_onDraw);
}

int
vioarr_canvas_end_frame(vioarr_canvas_t* canvas)
{
    CHECK(canvas == &g_canvas && g_canvasAlive);
    return 0;
}

void
vioarr_surface_free(vioarr_canvas_t* canvas, vioarr_surface_t* surface)
{
    __RequireDrawJob("vioarr_surface_free");
    CHECK(canvas == &g_canvas && g_canvasAlive);
    CHECK(!surface->Freed);
    surface->Freed = 1;
}

/** The draw job must have the lock when it reads the surfaces, and may not have it when it draws. */
static void
__RequireStateLock(const char* call, int held)
{
    __RequireDrawJob(call);
    if (g_locksHeld != held) {
        __Fail("%s was called with %i locks, expected %i", call, g_locksHeld, held);
    }
}

/** The steps of a frame must come in this order. Every frame has one upload here. */
static void
__Step(const char* call, enum FrameStep before, enum FrameStep now, int locks)
{
    __RequireStateLock(call, locks);
    if (g_frameStep != before) {
        __Fail("%s was called at step %i of a frame, expected %i", call, (int)g_frameStep, (int)before);
    }
    g_frameStep = now;
}

void
vioarr_uploads_collect(vioarr_frame_t* frame)
{
    __Step("vioarr_uploads_collect", FRAME_ENDED, FRAME_COLLECTED, 1);
    CHECK(frame->count == 0 && frame->upload_count == 0);
    CHECK(vioarr_frame_add_upload(frame) != NULL);
}

void
vioarr_surface_upload(vioarr_canvas_t* canvas, vioarr_upload_t* upload)
{
    __Step("vioarr_surface_upload", FRAME_COLLECTED, FRAME_UPLOADED, 0);
    CHECK(canvas == &g_canvas && upload->surface == NULL);
}

void
vioarr_uploads_finish(vioarr_frame_t* frame)
{
    __Step("vioarr_uploads_finish", FRAME_UPLOADED, FRAME_RELEASED, 1);
    CHECK(frame->upload_count == 1);
}

void
vioarr_surface_collect(vioarr_surface_t* surface, vioarr_frame_t* frame, int originX, int originY)
{
    vioarr_frame_item_t* item = vioarr_frame_add(frame);

    __RequireStateLock("vioarr_surface_collect", 1);
    CHECK(item != NULL && item->surface == NULL && !surface->Freed && originX == 0 && originY == 0);
    item->surface = surface;
}

void
vioarr_surface_draw(vioarr_canvas_t* canvas, vioarr_frame_item_t* item)
{
    __Step("vioarr_surface_draw", FRAME_RELEASED, FRAME_RELEASED, 0);
    CHECK(canvas == &g_canvas && !item->surface->Freed);
    CHECK(g_surfaceDraws < MOST_DRAWS);
    g_drawOrder[g_surfaceDraws++] = item->surface;
    __RunHook(&g_onSurface);
}

void
vioarr_surface_end_frame(vioarr_frame_item_t* item, enum vioarr_show_result result)
{
    __RequireStateLock("vioarr_surface_end_frame", 1);
    CHECK(g_frameStep == FRAME_ENDED && !item->surface->Freed);
    CHECK(result == g_lastShow);
    g_surfaceEnds[result]++;
}

vioarr_region_t*
vioarr_surface_region(vioarr_surface_t* surface)
{
    (void)surface;
    return g_screen.Region;
}

// the surface that was told last that it has the focus
static vioarr_surface_t* g_focused;

// what every surface answers as its level
static int g_surfaceLevel = 1;

int      vioarr_surface_client(vioarr_surface_t* surface) { (void)surface; return 1; }
int      vioarr_surface_level(vioarr_surface_t* surface) { (void)surface; return g_surfaceLevel; }
int      vioarr_surface_visible(vioarr_surface_t* surface) { return !surface->Hidden; }
void     vioarr_surface_set_level(vioarr_surface_t* surface, int level) { (void)surface; (void)level; }

element_t* vioarr_surface_window_element(vioarr_surface_t* surface) { return &surface->Element; }

void
vioarr_surface_focus(vioarr_surface_t* surface, int focus)
{
    g_focused = focus ? surface : NULL;
}

vioarr_surface_t*
vioarr_surface_parent(vioarr_surface_t* surface, int upperMost)
{
    (void)upperMost;
    return surface;
}

vioarr_surface_t*
vioarr_surface_at(vioarr_surface_t* surface, int x, int y, int* localX, int* localY)
{
    (void)x; (void)y; (void)localX; (void)localY;
    return surface;
}

vioarr_screen_t*
vioarr_screen_create(video_output_t* output)
{
    __RequireDrawJob("vioarr_screen_create");
    CHECK(*output == 0);
    __RunHook(&g_onCreate);
    if (g_screenFails) {
        return NULL;
    }
    g_screenAlive = 1;
    g_screen.Region = vioarr_region_create();
    CHECK(g_screen.Region != NULL);
    vioarr_region_add(g_screen.Region, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    g_screen.Renderer = vioarr_renderer_create(&g_screen, SCREEN_WIDTH, SCREEN_HEIGHT);
    CHECK(g_screen.Renderer != NULL);
    return &g_screen;
}

void
vioarr_screen_destroy(vioarr_screen_t* screen)
{
    __RequireDrawJob("vioarr_screen_destroy");
    CHECK(screen == &g_screen && g_screenAlive);
    CHECK(!g_holdsEngineLock);
    __RunHook(&g_onDestroy);
    vioarr_renderer_destroy(screen->Renderer);
    free(screen->Region);

    // memory that is still named here would not count as a leak
    memset(screen, 0, sizeof(*screen));
    g_screenAlive = 0;
}

vioarr_region_t*   vioarr_screen_region(vioarr_screen_t* screen) { return screen->Region; }
vioarr_renderer_t* vioarr_screen_renderer(vioarr_screen_t* screen) { return screen->Renderer; }

unsigned int
vioarr_screen_refresh_rate(vioarr_screen_t* screen)
{
    CHECK(screen == &g_screen && g_screenAlive);
    return REFRESH_MILLIHERTZ;
}

/**
 * Shows a frame. The first g_failShows calls fail, and a lost screen says so in every call.
 */
enum vioarr_show_result
vioarr_screen_show(vioarr_screen_t* screen)
{
    __RequireDrawJob("vioarr_screen_show");
    CHECK(screen == &g_screen && g_screenAlive);
    if (g_holdsEngineLock || g_locksHeld != 0) {
        __Fail("a lock is held during a show");
    }
    g_shows++;
    CHECK(g_shows == g_draws);
    if (g_shows > g_allowedShows) {
        __Fail("frame %u was shown, only %u were expected", g_shows, g_allowedShows);
    }
    CHECK(g_frameStep == FRAME_RELEASED);
    __RunHook(&g_onShow);
    g_frameStep = FRAME_ENDED;
    g_lastShow = VIOARR_SHOW_OK;
    if (g_loseScreen) {
        g_lastShow = VIOARR_SHOW_LOST;
    }
    else if (g_failShows != 0) {
        g_failShows--;
        g_lastShow = VIOARR_SHOW_FAILED;
    }
    return g_lastShow;
}

// ---------------------------------------------------------------------------------------------
// What the cases have in common

/**
 * Waits until the draw job waits for a request once more than when this was called before, or
 * until it ends.
 */
static void
__WaitForDrawJob(void)
{
    static unsigned int seen;

    pthread_mutex_lock(&g_lock);
    while (g_idleWaits == seen && !g_drawJobEnded) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    seen = g_idleWaits;
    pthread_mutex_unlock(&g_lock);
}

static int
__HasDrawJobEnded(void)
{
    int ended;

    pthread_mutex_lock(&g_lock);
    ended = g_drawJobEnded;
    pthread_mutex_unlock(&g_lock);
    return ended;
}

static void
__WaitUntilIdle(void)
{
    __WaitForDrawJob();
    if (__HasDrawJobEnded()) {
        __Fail("the draw job ended");
    }
}

static void
__WaitUntilEnded(void)
{
    __WaitForDrawJob();
    if (!__HasDrawJobEnded()) {
        __Fail("the draw job waits, it must have ended");
    }
}

static void
__RequestAndWait(void)
{
    vioarr_engine_request_redraw();
    __WaitUntilIdle();
}

static void
__Start(unsigned int allowedShows)
{
    g_allowedShows = allowedShows;
    CHECK(vioarr_engine_initialize() == 0);
}

/**
 * Starts an engine that ends in its first frame. The end can come before the caller sees that
 * the engine ran, so the result of the start says nothing.
 */
static void
__StartAndEnd(unsigned int allowedShows)
{
    g_allowedShows = allowedShows;
    (void)vioarr_engine_initialize();
}

static void
__StopAndCheck(enum vioarr_engine_result result)
{
    CHECK(vioarr_engine_stop() == result);
    CHECK(__HasDrawJobEnded());
    CHECK(g_jobsJoined == 1);
}

static unsigned int
__CountNotifies(void)
{
    unsigned int notifies;

    pthread_mutex_lock(&g_lock);
    notifies = g_notifies;
    pthread_mutex_unlock(&g_lock);
    return notifies;
}

static void
__WaitForNotify(unsigned int notifies)
{
    pthread_mutex_lock(&g_lock);
    while (g_notifies == notifies) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);
}

static void*
__SyncThread(void* argument)
{
    (void)argument;
    g_syncResult = vioarr_engine_sync();
    pthread_mutex_lock(&g_lock);
    g_syncEnded = 1;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void*
__WaitThread(void* argument)
{
    (void)argument;
    g_stopResult = vioarr_engine_wait();
    pthread_mutex_lock(&g_lock);
    g_otherWaits++;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void*
__StopThread(void* argument)
{
    (void)argument;
    g_stopResult = vioarr_engine_stop();
    return NULL;
}

/**
 * Stops the engine on another thread, and returns when the engine has been told. The draw job
 * calls this, so the stop can not have finished.
 */
static void
__StopFromAnotherThread(void)
{
    unsigned int notifies = __CountNotifies();

    CHECK(pthread_create(&g_stopper, NULL, __StopThread, NULL) == 0);
    __WaitForNotify(notifies);
}

static void
__JoinStopper(enum vioarr_engine_result result)
{
    // the thread was started before the draw job ended
    __WaitUntilEnded();
    CHECK(pthread_join(g_stopper, NULL) == 0);
    CHECK(g_stopResult == result);
    CHECK(g_jobsJoined == 1);
}

static void
__RequestThreeTimes(void)
{
    vioarr_engine_request_redraw();
    vioarr_engine_request_redraw();
    vioarr_engine_request_redraw();
}

// ---------------------------------------------------------------------------------------------
// The cases

static void
__TestStartAndStop(void)
{
    __Start(1);
    __WaitUntilIdle();
    CHECK(g_draws == 1 && g_shows == 1);
    CHECK(vioarr_engine_x_minimum() == 0 && vioarr_engine_y_minimum() == 0);
    CHECK(vioarr_engine_x_maximum() == SCREEN_WIDTH && vioarr_engine_y_maximum() == SCREEN_HEIGHT);
    CHECK(vioarr_engine_largest_picture() == LARGEST_PICTURE);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);

    // a request can come after the end of the engine
    CHECK(vioarr_engine_largest_picture() == LARGEST_PICTURE);
    CHECK(g_draws == 1);
    CHECK(__CountInLog("ended after 1 frames for 1 requests") == 1);
    CHECK(__CountInLog("not shown") == 0);
}

static void
__TestSecondStop(void)
{
    __Start(1);
    __WaitUntilIdle();
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
    CHECK(vioarr_engine_stop() == VIOARR_ENGINE_STOPPED);
    CHECK(g_jobsJoined == 1);
}

static void
__TestStopBeforeStart(void)
{
    CHECK(vioarr_engine_stop() == VIOARR_ENGINE_STOPPED);
    CHECK(g_jobsJoined == 0);
    __Start(1);
    __WaitUntilIdle();
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestTwoStops(void)
{
    enum vioarr_engine_result result;

    __Start(1);
    __WaitUntilIdle();
    CHECK(pthread_create(&g_stopper, NULL, __StopThread, NULL) == 0);
    result = vioarr_engine_stop();
    CHECK(result == VIOARR_ENGINE_STOPPED);
    __JoinStopper(VIOARR_ENGINE_STOPPED);
}

static void
__TestSecondStart(void)
{
    __Start(2);
    __WaitUntilIdle();
    CHECK(vioarr_engine_initialize() == -1);
    __RequestAndWait();
    CHECK(g_draws == 2);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
    CHECK(vioarr_engine_initialize() == -1);
}

static void
__TestRequests(void)
{
    __Start(4);
    __WaitUntilIdle();
    for (unsigned int i = 2; i <= 4; i++) {
        __RequestAndWait();
        CHECK(g_draws == i && g_shows == i);
    }
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
    CHECK(__CountInLog("ended after 4 frames for 4 requests") == 1);
}

static void
__TestRequestDuringDraw(void)
{
    g_onDraw = __RequestThreeTimes;
    __Start(2);
    __WaitUntilIdle();
    CHECK(g_shows == 2);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestRequestDuringShow(void)
{
    g_onShow = __RequestThreeTimes;
    __Start(2);
    __WaitUntilIdle();
    CHECK(g_shows == 2);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static vioarr_surface_t g_surface;

static int
__IsSurfaceFreed(void)
{
    int freed;

    pthread_mutex_lock(&g_lock);
    freed = g_surface.Freed;
    pthread_mutex_unlock(&g_lock);
    return freed;
}

static void
__Register(vioarr_surface_t* surface)
{
    vioarr_state_lock();
    vioarr_manager_register_surface(surface);
    vioarr_state_unlock();
}

static void
__Unregister(vioarr_surface_t* surface)
{
    vioarr_state_lock();
    vioarr_manager_unregister_surface(surface);
    vioarr_state_unlock();
}

static void
__TestSurface(void)
{
    __Start(3);
    __WaitUntilIdle();
    __Register(&g_surface);
    __RequestAndWait();
    CHECK(g_surfaceDraws == 1 && g_surfaceEnds[VIOARR_SHOW_OK] == 1);

    // the draw job frees it at the start of the frame that the call asks for
    __Unregister(&g_surface);
    CHECK(vioarr_engine_queue_cleanup(&g_surface) == 0);
    __WaitUntilIdle();
    CHECK(g_surface.Freed && g_surfaceDraws == 1);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

/** The surfaces of a frame hear what became of it. */
static void
__TestSurfaceInFailedShow(void)
{
    __Start(4);
    __WaitUntilIdle();
    __Register(&g_surface);
    pthread_mutex_lock(&g_lock);
    g_failShows = 2;
    pthread_mutex_unlock(&g_lock);
    __RequestAndWait();
    CHECK(g_surfaceDraws == 3 && g_surfaceEnds[VIOARR_SHOW_FAILED] == 2 && g_surfaceEnds[VIOARR_SHOW_OK] == 1);
    __Unregister(&g_surface);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestSurfaceTwice(void)
{
    // the second call is refused, and the list still has the surface once
    __Start(3);
    __WaitUntilIdle();
    __Register(&g_surface);
    __Register(&g_surface);
    CHECK(__CountInLog("the surface is in the list already") == 1);
    __RequestAndWait();
    CHECK(g_surfaceDraws == 1);

    __Unregister(&g_surface);
    __Unregister(&g_surface);
    __RequestAndWait();
    CHECK(g_surfaceDraws == 1);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestSurfaceOfAnotherLevel(void)
{
    // the surface knows another level than the list. It must leave the list all the same
    __Start(3);
    __WaitUntilIdle();
    __Register(&g_surface);
    __RequestAndWait();
    CHECK(g_surfaceDraws == 1);

    g_surfaceLevel = SURFACE_LEVELS - 1;
    __Unregister(&g_surface);
    __RequestAndWait();
    CHECK(g_surfaceDraws == 1);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static vioarr_surface_t g_surfaceBehind;

static void*
__LeaveThread(void* argument)
{
    (void)argument;
    vioarr_state_lock();
    vioarr_manager_unregister_surface(&g_surface);
    CHECK(vioarr_engine_queue_cleanup(&g_surface) == 0);
    vioarr_state_unlock();
    return NULL;
}

static void
__LeaveFromAnotherThread(void)
{
    pthread_t thread;

    // a request does not wait for the frame, or this would hang
    CHECK(pthread_create(&thread, NULL, __LeaveThread, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
}

static void
__TestSurfaceLeavesDuringDraw(void)
{
    __Start(3);
    __WaitUntilIdle();
    __Register(&g_surface);
    __Register(&g_surfaceBehind);

    // The surface leaves while it is drawn. The frame goes on with it and with the one behind it, and
    // the next frame has only that one.
    g_onSurface = __LeaveFromAnotherThread;
    vioarr_engine_request_redraw();
    __WaitUntilIdle();
    CHECK(g_shows == 3);
    CHECK(g_surfaceDraws == 3 && g_surfaceEnds[VIOARR_SHOW_OK] == 3);
    CHECK(g_drawOrder[0] == &g_surface && g_drawOrder[1] == &g_surfaceBehind && g_drawOrder[2] == &g_surfaceBehind);
    CHECK(g_surface.Freed && !g_surfaceBehind.Freed);
    __Unregister(&g_surfaceBehind);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestSurfaceShownAndHidden(void)
{
    static vioarr_surface_t third;

    __Start(4);
    __WaitUntilIdle();
    __Register(&g_surface);
    __Register(&g_surfaceBehind);
    __Register(&third);

    // two windows are shown for the first time. Each gets the focus and goes to the top
    vioarr_state_lock();
    vioarr_manager_on_visibility_change(&g_surface);
    vioarr_manager_on_visibility_change(&third);
    vioarr_state_unlock();
    __RequestAndWait();
    CHECK(g_surfaceDraws == 3 && g_focused == &third);
    CHECK(g_drawOrder[0] == &g_surfaceBehind && g_drawOrder[1] == &g_surface && g_drawOrder[2] == &third);

    // the top window is hidden, and the highest one that is visible gets the focus
    vioarr_state_lock();
    third.Hidden = 1;
    vioarr_manager_on_visibility_change(&third);
    vioarr_state_unlock();
    __RequestAndWait();
    CHECK(g_focused == &g_surface);

    // a window goes below the others, and up again
    vioarr_state_lock();
    vioarr_manager_change_level(&g_surface, 0);
    vioarr_manager_change_level(&g_surface, SURFACE_LEVELS);
    vioarr_state_unlock();
    CHECK(__CountInLog("there is no level 4") == 1);
    __RequestAndWait();
    CHECK(g_drawOrder[6] == &g_surface);

    __Unregister(&g_surface);
    CHECK(g_focused == &g_surfaceBehind);
    __Unregister(&g_surfaceBehind);
    __Unregister(&third);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__QueueSurfaceAndStop(void)
{
    CHECK(vioarr_engine_queue_cleanup(&g_surface) == 0);
    __StopFromAnotherThread();
}

static void
__TestSurfaceAtTheEnd(void)
{
    // no frame comes any more, so the end of the renderer must free the surface
    g_onShow = __QueueSurfaceAndStop;
    __StartAndEnd(1);
    __JoinStopper(VIOARR_ENGINE_STOPPED);
    CHECK(g_surface.Freed);
}

static void*
__QueueThread(void* argument)
{
    (void)argument;
    CHECK(vioarr_engine_queue_cleanup(&g_surface) == 0);
    return NULL;
}

static void
__QueueFromAnotherThread(void)
{
    pthread_t thread;

    // the draw waits for the call here, so a call that waits for the draw would hang
    CHECK(pthread_create(&thread, NULL, __QueueThread, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
}

static void
__TestSurfaceDuringDraw(void)
{
    g_onDraw = __QueueFromAnotherThread;
    __Start(2);
    __WaitUntilIdle();
    CHECK(g_surface.Freed && g_shows == 2);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__QueueIsRefused(void)
{
    CHECK(vioarr_engine_queue_cleanup(&g_surface) == -1);
}

static void
__TestSurfaceAfterTheEnd(void)
{
    // there is no renderer before the start, while the screen is freed and after the end
    __QueueIsRefused();
    g_loseScreen = 1;
    g_onDestroy  = __QueueIsRefused;
    __StartAndEnd(1);
    __WaitUntilEnded();
    __QueueIsRefused();
    CHECK(g_onDestroy == NULL && !g_surface.Freed);
    __StopAndCheck(VIOARR_ENGINE_SCREEN_LOST);
    __QueueIsRefused();
}

static void
__TestSync(void)
{
    __Start(3);
    __WaitUntilIdle();
    CHECK(vioarr_engine_frame_count() == 1);

    // the frame of the call is shown, and the surface before the call is freed
    CHECK(vioarr_engine_queue_cleanup(&g_surface) == 0);
    CHECK(vioarr_engine_sync() == 0);
    CHECK(vioarr_engine_frame_count() >= 2);
    CHECK(__IsSurfaceFreed());
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
    CHECK(vioarr_engine_sync() == -1);
}

static void
__LoseScreen(void)
{
    g_loseScreen = 1;
}

static void
__StartSync(void)
{
    unsigned int notifies = __CountNotifies();

    CHECK(pthread_create(&g_syncer, NULL, __SyncThread, NULL) == 0);
    __WaitForNotify(notifies);
    g_onShow = __LoseScreen;
}

static void
__TestSyncDuringShow(void)
{
    __Start(3);
    __WaitUntilIdle();

    // The call comes during the show of frame 2. That frame was drawn before it and is no answer
    // to it, and frame 3 is never shown.
    g_onShow = __StartSync;
    vioarr_engine_request_redraw();
    __WaitUntilEnded();
    CHECK(pthread_join(g_syncer, NULL) == 0);
    CHECK(g_shows == 3 && g_syncResult == -1);
    __StopAndCheck(VIOARR_ENGINE_SCREEN_LOST);
}

/**
 * Asks for a frame during the show, which wakes the job that waits in the sync. It must look and
 * wait again, as its frame is not shown yet.
 */
static void
__RequestDuringSync(void)
{
    unsigned int waits;

    pthread_mutex_lock(&g_lock);
    waits = g_otherWaits;
    pthread_mutex_unlock(&g_lock);

    vioarr_engine_request_redraw();
    pthread_mutex_lock(&g_lock);
    while (g_otherWaits == waits && !g_syncEnded) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    CHECK(!g_syncEnded);
    pthread_mutex_unlock(&g_lock);
}

static void
__TestRequestDuringSync(void)
{
    __Start(3);
    __WaitUntilIdle();
    g_onShow = __RequestDuringSync;
    CHECK(pthread_create(&g_syncer, NULL, __SyncThread, NULL) == 0);
    CHECK(pthread_join(g_syncer, NULL) == 0);
    CHECK(g_syncResult == 0 && vioarr_engine_frame_count() >= 2);
    __WaitUntilIdle();
    CHECK(g_shows == 3);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestSyncOfLostScreen(void)
{
    __Start(2);
    __WaitUntilIdle();
    g_loseScreen = 1;
    CHECK(vioarr_engine_sync() == -1);
    __WaitUntilEnded();
    CHECK(vioarr_engine_frame_count() == 1);
    __StopAndCheck(VIOARR_ENGINE_SCREEN_LOST);
}

static void
__TestWait(void)
{
    unsigned int waits;

    // an engine that never ran has nothing to wait for
    CHECK(vioarr_engine_wait() == VIOARR_ENGINE_STOPPED);
    __Start(2);
    __WaitUntilIdle();
    pthread_mutex_lock(&g_lock);
    waits = g_otherWaits;
    pthread_mutex_unlock(&g_lock);
    CHECK(pthread_create(&g_stopper, NULL, __WaitThread, NULL) == 0);

    // the thread waits before the screen is lost
    pthread_mutex_lock(&g_lock);
    while (g_otherWaits == waits) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    g_loseScreen = 1;
    vioarr_engine_request_redraw();
    CHECK(pthread_join(g_stopper, NULL) == 0);
    CHECK(g_stopResult == VIOARR_ENGINE_SCREEN_LOST);
    CHECK(vioarr_engine_wait() == VIOARR_ENGINE_SCREEN_LOST);
    __StopAndCheck(VIOARR_ENGINE_SCREEN_LOST);
    CHECK(vioarr_engine_wait() == VIOARR_ENGINE_SCREEN_LOST);
}

static void
__TestFailedShows(void)
{
    g_failShows = 3;
    __Start(4 + FAILURE_LIMIT);
    __WaitUntilIdle();
    CHECK(g_shows == 4);
    CHECK(g_pauses == 3 && g_timedWaits == 3);
    CHECK(__CountInLog("a frame was not shown, trying again") == 1);

    // 3 failures before and 9 now are no 10 in a row
    g_failShows = FAILURE_LIMIT - 1U;
    __RequestAndWait();
    CHECK(g_shows == 4 + FAILURE_LIMIT);
    CHECK(__CountInLog("a frame was not shown, trying again") == 2);
    CHECK(vioarr_engine_stop() == VIOARR_ENGINE_STOPPED);
    CHECK(__CountInLog("lost") == 0);
    CHECK(__CountInLog("ended after 2 frames for 2 requests") == 1);
}

static void
__TestTooManyFailures(void)
{
    g_failShows = 1000;
    __StartAndEnd(FAILURE_LIMIT);
    __WaitUntilEnded();
    CHECK(g_shows == FAILURE_LIMIT);
    CHECK(g_pauses == FAILURE_LIMIT - 1U);
    CHECK(__CountInLog("a frame was not shown, trying again") == 1);
    CHECK(__CountInLog("10 frames in a row were not shown") == 1);
    __StopAndCheck(VIOARR_ENGINE_SCREEN_LOST);
    CHECK(vioarr_engine_stop() == VIOARR_ENGINE_SCREEN_LOST);
}

static void
__TestNoClock(void)
{
    // the engine tries again at once, and still not without an end
    g_clockFails = 1;
    g_failShows  = 3;
    __Start(4);
    __WaitUntilIdle();
    CHECK(g_shows == 4 && g_timedWaits == 0);
    CHECK(__CountInLog("failed to read the clock") == 3);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestLostScreen(void)
{
    __Start(2);
    __WaitUntilIdle();
    g_loseScreen = 1;
    vioarr_engine_request_redraw();
    __WaitUntilEnded();
    CHECK(g_shows == 2 && g_pauses == 0);
    CHECK(__CountInLog("the screen is lost") == 1);

    // requests of an engine that has ended change nothing
    vioarr_engine_request_redraw();
    __StopAndCheck(VIOARR_ENGINE_SCREEN_LOST);
}

static void
__TestRequestDuringFailedShow(void)
{
    g_failShows = 1;
    g_onShow = __RequestThreeTimes;
    __Start(3);
    __WaitUntilIdle();
    CHECK(g_shows == 3);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestRequestDuringPause(void)
{
    g_failShows = 1;
    g_onPause = __RequestThreeTimes;
    __Start(3);
    __WaitUntilIdle();

    // the pause goes on to the same time, and the request gives one more frame
    CHECK(g_pauses == 1 && g_timedWaits == 2);
    CHECK(g_shows == 3);
    __StopAndCheck(VIOARR_ENGINE_STOPPED);
}

static void
__TestStopDuringPause(void)
{
    g_failShows = 1;
    g_onPause = __StopFromAnotherThread;
    __StartAndEnd(1);
    __JoinStopper(VIOARR_ENGINE_STOPPED);
    CHECK(g_shows == 1 && g_timedWaits == 1);
}

static void
__TestStopDuringShow(void)
{
    g_onShow = __StopFromAnotherThread;
    __StartAndEnd(1);
    __JoinStopper(VIOARR_ENGINE_STOPPED);
    CHECK(g_shows == 1);
}

static void
__RequestAndStop(void)
{
    vioarr_engine_request_redraw();
    __StopFromAnotherThread();
}

static void
__TestStopWithRequest(void)
{
    // the stop comes before the frame that was asked for
    g_onShow = __RequestAndStop;
    __StartAndEnd(1);
    __JoinStopper(VIOARR_ENGINE_STOPPED);
    CHECK(g_shows == 1);
}

static void
__TestStopDuringStart(void)
{
    g_onCreate = __StopFromAnotherThread;
    CHECK(vioarr_engine_initialize() == -1);
    __JoinStopper(VIOARR_ENGINE_STOPPED);
    CHECK(g_draws == 0);
}

static void
__TestNoScreen(void)
{
    g_screenFails = 1;
    CHECK(vioarr_engine_initialize() == -1);
    CHECK(__CountInLog("failed to create the screen") == 1);
    __StopAndCheck(VIOARR_ENGINE_START_FAILED);
    CHECK(g_draws == 0);
}

static void
__TestNoJob(void)
{
    g_jobFails = 1;
    CHECK(vioarr_engine_initialize() == -1);
    CHECK(__CountInLog("failed to queue the draw job") == 1);
    CHECK(vioarr_engine_stop() == VIOARR_ENGINE_START_FAILED);
    CHECK(g_jobsJoined == 0);
}

static const struct TestCase {
    const char* Name;
    void        (*Run)(void);
} g_cases[] = {
    { "start-and-stop", __TestStartAndStop },
    { "second-stop", __TestSecondStop },
    { "stop-before-start", __TestStopBeforeStart },
    { "two-stops", __TestTwoStops },
    { "second-start", __TestSecondStart },
    { "requests", __TestRequests },
    { "request-during-draw", __TestRequestDuringDraw },
    { "request-during-show", __TestRequestDuringShow },
    { "surface", __TestSurface },
    { "surface-in-failed-show", __TestSurfaceInFailedShow },
    { "surface-twice", __TestSurfaceTwice },
    { "surface-of-another-level", __TestSurfaceOfAnotherLevel },
    { "surface-leaves-during-draw", __TestSurfaceLeavesDuringDraw },
    { "surface-shown-and-hidden", __TestSurfaceShownAndHidden },
    { "surface-during-draw", __TestSurfaceDuringDraw },
    { "surface-after-the-end", __TestSurfaceAfterTheEnd },
    { "sync", __TestSync },
    { "sync-during-show", __TestSyncDuringShow },
    { "request-during-sync", __TestRequestDuringSync },
    { "sync-of-lost-screen", __TestSyncOfLostScreen },
    { "wait", __TestWait },
    { "surface-at-the-end", __TestSurfaceAtTheEnd },
    { "failed-shows", __TestFailedShows },
    { "too-many-failures", __TestTooManyFailures },
    { "no-clock", __TestNoClock },
    { "lost-screen", __TestLostScreen },
    { "request-during-failed-show", __TestRequestDuringFailedShow },
    { "request-during-pause", __TestRequestDuringPause },
    { "stop-during-pause", __TestStopDuringPause },
    { "stop-during-show", __TestStopDuringShow },
    { "stop-with-request", __TestStopWithRequest },
    { "stop-during-start", __TestStopDuringStart },
    { "no-screen", __TestNoScreen },
    { "no-job", __TestNoJob }
};

int
main(int argc, char** argv)
{
    size_t i;

    // without a name, the runner gets the list
    if (argc != 2) {
        for (i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
            printf("%s\n", g_cases[i].Name);
        }
        return 0;
    }
    for (i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (strcmp(g_cases[i].Name, argv[1]) == 0) {
            g_caseName = g_cases[i].Name;
            g_cases[i].Run();
            printf("PASS %s\n", g_caseName);
            return 0;
        }
    }
    printf("there is no case %s\n", argv[1]);
    return 2;
}
