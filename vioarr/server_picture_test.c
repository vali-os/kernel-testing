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
 * What the whole Vioarr server needs on a Linux host, for testing/vioarr/server_picture_test.py.
 * The server and one of its two entries run unchanged, with the EGL and the OpenGL ES of the host.
 * This file stands in for the rest:
 * - The window is a pbuffer. The linker sends the EGL calls that need a window here (--wrap).
 * - Jobs are threads. A sleep of the entry takes no time. It writes the picture that is on the
 *   screen to place-<number>.ppm in the working directory.
 * - Shared memory comes from the heap. An attachment is a mapping of its own, which must be gone
 *   before the memory is.
 * - gracht and the handle service of the kernel (session_host.h). Only the real entry may register the
 *   protocols, and only after the screen works. One client opens a session there, and gets the handle
 *   of the server. An event to another client is refused.
 * - The display session, which screen_test.py checks.
 *
 * A third program has no scene. Its entry is in this file. It lets the engine end while a surface
 * waits for the draw job.
 *
 * Every GL call that makes or frees an object must have a context, and no object may be left at
 * the end. The steps of the end are written down, and each case knows their order.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <ddk/service/service.h>
#include <errno.h>
#include <gracht/server.h>
#include <os/convert/grants.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vioarr_buffer.h"
#include "vioarr_engine.h"
#include "vioarr_manager.h"
#include "vioarr_memory.h"
#include "vioarr_objects.h"
#include "vioarr_screen.h"
#include "vioarr_server.h"
#include "vioarr_state.h"
#include "vioarr_surface.h"
#include "screen/vioarr_display_vali.h"
#include "../vioarr_request.h"
#include "../vioarr_sessions.h"
#include "wm_core_service_server.h"
#include "token_host.h"

#define ENTRY_JOB 11U
#define DRAW_JOB  12U
#define CLEANUP_JOB 13U

#define LEAST_DRAW_STACK (8U * 1024U * 1024U)
#define PLACE_US         10000000U
#define PLACES           2
#define MEMORY_ID        100
#define POOL_ID          200
#define NEVER            (-1)
#define SERVER_HANDLE    4242U
#define PROTOCOLS        8
#define CLIENT           70001
#define PRINCIPAL        1234U

/** What ends a run early. */
enum Fault {
    FAULT_NONE,
    FAULT_START,      // the display can not be opened
    FAULT_MEMORY,     // no shared memory
    FAULT_ATTACH,     // the server can not attach to the memory
    FAULT_MAP,        // the server can not map the memory
    FAULT_SLEEP       // the wait at a place fails
};

/**
 * LostAfter: The window is lost at the first swap after this many sleeps, or NEVER. 0 loses the
 *            first swap of all.
 * ExitCode, Steps: How the process must end, and the steps of the end.
 * Log: A text that must be in the log once.
 */
struct TestCase {
    const char* Name;
    int         Width;
    int         Height;
    enum Fault  Fault;
    int         LostAfter;
    int         ExitCode;
    const char* Steps;
    const char* Log;
};

struct Memory {
    void*               Bytes;
    size_t              Size;
    GrantTokenOptions_t Options; // of the token that the server used
    int                 Attachments;
    int                 IsReleased; // the program has given its own handle back
};

static const struct TestCase* g_case;

static pthread_mutex_t   g_lock    = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_changed = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t   g_textLock = PTHREAD_MUTEX_INITIALIZER; // guards the steps and the log
static pthread_t         g_entryThread;
static pthread_t         g_drawThread;
static _Thread_local int g_holdsEngineLock;
static unsigned int      g_notifies;
static int               g_exitCode = NEVER;

static struct Memory g_memory;
static uint8_t*      g_screen; // the frame of the last swap, from the bottom to the top
static int           g_sleeps;
static int           g_swaps;
static int           g_objects;
static _Atomic(int)  g_textures;
static char          g_steps[512];
static char          g_log[16384];
static _Atomic(int)  g_errors;     // the errors of the server
static _Atomic(int)  g_entryLines; // the log lines of the test entry
static _Atomic(int)  g_buffers;    // the references to buffers
static int           g_drawJobs;   // the draw jobs that nobody joined

// Whether this thread is the draw job, and whether the entry waits for it.
static _Thread_local int g_isDrawJob;
static int               g_entryWaits;

// The draw job goes on after a wait only when the entry waits for it, or when the entry has freed
// the memory of the surfaces without a wait.
static int g_drawIsSlow;

// The draw job waits for a request, and has seen this many notifications.
static int          g_drawWaits;
static unsigned int g_drawNotifies;
static int          g_drawEnded;

// A surface is destroyed while the show of a lost window goes on.
static enum LostShow {
    LOST_SHOW_NONE,
    LOST_SHOW_WANTED,  // the next lost show stops until the state is ENDS
    LOST_SHOW_STARTED,
    LOST_SHOW_ENDS
} g_lostShow;

// The protocols that are registered now, and the jobs of the sessions that nobody joined.
static int       g_protocols;
static int       g_cleanupJobs;
static pthread_t g_cleanupThread;

// The entry of the server, which the runtime calls.
void ServiceInitialize(struct ServiceStartupOptions* options);

// The gracht server of the runtime. The server never looks into it.
static char g_runtimeServer;

static void
Fail(const char* format, ...)
{
    va_list arguments;

    printf("FAIL %s: ", g_case->Name);
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\nsteps: %s\nlog:\n%s\n", g_steps, g_log);
    fflush(stdout);
    _Exit(1);
}
#define CHECK(condition) do { if (!(condition)) { Fail("line %i: %s", __LINE__, #condition); } } while (0)

#define HOST_LOCKS_HELD g_holdsEngineLock
#include "session_host.h"

static void
Step(const char* name)
{
    pthread_mutex_lock(&g_textLock);
    if (g_steps[0] != '\0') {
        strcat(g_steps, " ");
    }
    strcat(g_steps, name);
    pthread_mutex_unlock(&g_textLock);
}

static void
AddToLog(const char* format, va_list arguments, const char* end)
{
    size_t used;

    pthread_mutex_lock(&g_textLock);
    used = strlen(g_log);
    vsnprintf(&g_log[used], sizeof(g_log) - used, format, arguments);
    used = strlen(g_log);
    snprintf(&g_log[used], sizeof(g_log) - used, "%s", end);
    pthread_mutex_unlock(&g_textLock);
}

/** The log of the server. The runner renames fprintf in its files. */
int
server_log(FILE* stream, const char* format, ...)
{
    va_list arguments;

    if (stream == stderr) {
        g_errors++;
    }
    va_start(arguments, format);
    AddToLog(format, arguments, "");
    va_end(arguments);
    return 0;
}

/** The log of the test entry. */
void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    // syslogd does not draw the trace level on the screen
    CHECK(level != OSSYSLOGLEVEL_TRACE);
    if (strstr(format, "PASS") != NULL || strstr(format, "FAIL") != NULL) {
        Step("last-line");
    }
    g_entryLines++;
    va_start(arguments, format);
    AddToLog(format, arguments, "\n");
    va_end(arguments);
}

// ---------------------------------------------------------------------------------------------
// The jobs of usched

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(!g_holdsEngineLock);
    pthread_mutex_lock(&g_lock);
    g_holdsEngineLock = 1;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(g_holdsEngineLock);
    g_holdsEngineLock = 0;
    pthread_mutex_unlock(&g_lock);
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    (void)condition;
    CHECK(g_holdsEngineLock);
    g_notifies++;
    pthread_cond_broadcast(&g_changed);
}

/** Must be called with the lock held. */
static void
SetEntryWaits(int waits)
{
    if (!g_isDrawJob) {
        g_entryWaits = waits;
        pthread_cond_broadcast(&g_changed);
    }
}

int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    unsigned int notifies = g_notifies;

    (void)condition;
    (void)mutex;
    CHECK(g_holdsEngineLock);
    if (until != NULL) {
        errno = ETIME;
        return -1;
    }
    g_holdsEngineLock = 0;
    SetEntryWaits(1);
    if (g_isDrawJob) {
        g_drawWaits = 1;
        g_drawNotifies = notifies;
        pthread_cond_broadcast(&g_changed);
    }
    while (g_notifies == notifies) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    SetEntryWaits(0);
    if (g_isDrawJob) {
        g_drawWaits = 0;
    }

    while (g_isDrawJob && g_drawIsSlow && !g_entryWaits && g_memory.Attachments != 0) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    g_holdsEngineLock = 1;
    return 0;
}

/**
 * Makes the draw job slow from its next request on. A draw job that is still on its way to its wait
 * would take that request without a wait, so it must have arrived there, or have ended. The caller
 * holds the lock.
 */
static void
SlowDrawJob(void)
{
    while (!g_drawEnded && (!g_drawWaits || g_notifies != g_drawNotifies)) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    g_drawIsSlow = 1;
}

int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    CHECK(microseconds != 0);
    *until = (struct timespec) { 1, 0 };
    return 0;
}

static void*
RunJob(void* argument)
{
    void**         job       = argument;
    usched_task_fn entry     = (usched_task_fn)job[0];
    void*          parameter = job[1];

    // the job of an entry never returns
    free(job);
    g_isDrawJob = pthread_equal(pthread_self(), g_drawThread);
    entry(parameter, NULL);

    pthread_mutex_lock(&g_lock);
    g_drawEnded = g_isDrawJob;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void
StartThread(pthread_t* thread, usched_task_fn entry, void* argument)
{
    void** job = malloc(2 * sizeof(void*));

    CHECK(job != NULL);
    job[0] = (void*)entry;
    job[1] = argument;
    CHECK(pthread_create(thread, NULL, RunJob, job) == 0);
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    if (argument == NULL) {
        CHECK(g_cleanupJobs == 0);
        g_cleanupJobs++;
        StartThread(&g_cleanupThread, entry, argument);
        return CLEANUP_JOB;
    }
    CHECK(argument == &g_runtimeServer);
    StartThread(&g_entryThread, entry, argument);
    return ENTRY_JOB;
}

void
usched_job_parameters_init(struct usched_job_parameters* parameters)
{
    memset(parameters, 0, sizeof(*parameters));
}

uuid_t
usched_job_queue3(usched_task_fn entry, void* argument, struct usched_job_parameters* parameters)
{
    CHECK(parameters->stack_size >= LEAST_DRAW_STACK && !parameters->detached);
    g_drawJobs++;
    StartThread(&g_drawThread, entry, argument);
    return DRAW_JOB;
}

int
usched_job_join(uuid_t job, int* exitCode)
{
    (void)exitCode;
    if (job == CLEANUP_JOB) {
        CHECK(pthread_join(g_cleanupThread, NULL) == 0);
        g_cleanupJobs--;
        return 0;
    }
    CHECK(job == DRAW_JOB && !g_holdsEngineLock);
    pthread_mutex_lock(&g_lock);
    SetEntryWaits(1);
    pthread_mutex_unlock(&g_lock);
    CHECK(pthread_join(g_drawThread, NULL) == 0);
    g_drawJobs--;
    return 0;
}

static void
WritePicture(int number)
{
    char   path[32];
    FILE*  file;
    size_t rowBytes = (size_t)g_case->Width * 4;

    snprintf(path, sizeof(path), "place-%i.ppm", number);
    file = fopen(path, "wb");
    CHECK(file != NULL && g_screen != NULL);
    fprintf(file, "P6\n%d %d\n255\n", g_case->Width, g_case->Height);
    for (int y = g_case->Height - 1; y >= 0; y--) {
        for (int x = 0; x < g_case->Width; x++) {
            fwrite(&g_screen[(size_t)y * rowBytes + (size_t)x * 4], 1, 3, file);
        }
    }
    CHECK(fclose(file) == 0);
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    CHECK(microseconds == PLACE_US && !g_holdsEngineLock);
    if (g_case->Fault == FAULT_SLEEP) {
        errno = EIO;
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    g_sleeps++;
    WritePicture(g_sleeps);
    if (g_sleeps == PLACES) {
        SlowDrawJob();
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/** The exit of an entry. The runner renames it in the entries. */
_Noreturn void
server_exit(int code)
{
    Step("exit");
    pthread_mutex_lock(&g_lock);
    CHECK(g_exitCode == NEVER);
    g_exitCode = code;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    pthread_exit(NULL);
}

// ---------------------------------------------------------------------------------------------
// Shared memory

oserr_t
SHMCreate(SHM_t* shm, OSHandle_t* handleOut)
{
    SHMHandle_t* handle;

    CHECK(shm->Size != 0 && shm->Flags == (SHM_COMMIT | SHM_CLEAN) && shm->Access == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    if (g_case->Fault == FAULT_MEMORY) {
        return OS_EOOM;
    }
    CHECK(g_memory.Bytes == NULL);
    handle = calloc(1, sizeof(*handle));
    g_memory.Bytes = calloc(1, shm->Size);
    g_memory.Size = shm->Size;
    CHECK(handle != NULL && g_memory.Bytes != NULL);

    handle->ID     = MEMORY_ID;
    handle->Buffer = g_memory.Bytes;
    handle->Length = shm->Size;
    *handleOut = (OSHandle_t) { .ID = handle->ID, .Type = OSHANDLE_SHM, .Payload = handle };
    return OS_EOK;
}

size_t
MemoryPageSize(void)
{
    return HOST_PAGE_SIZE;
}

oserr_t
OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    if (options->ResourceType == GrantTokenResourceTypeProvider) {
        return HostHandleTokenCreate(id, options, tokenOut);
    }
    CHECK(id == MEMORY_ID && g_memory.Bytes != NULL);
    return HostTokenCreate(id, g_memory.Size, options, tokenOut);
}

oserr_t
OSGrantTokenRevoke(uuid_t control)
{
    return HostHandleTokenRevoke(control);
}

oserr_t
SHMAttachToken(const GrantToken_t* token, OSHandle_t* handleOut)
{
    SHMHandle_t* handle;
    uuid_t       memory;
    oserr_t      status = HostTokenImport(token, &memory);

    if (status != OS_EOK) {
        return status;
    }
    CHECK(memory == MEMORY_ID && token->Options.Data.SHM.Offset == 0);
    if (g_case->Fault == FAULT_ATTACH) {
        return OS_EPERMISSIONS;
    }
    handle = calloc(1, sizeof(*handle));
    CHECK(handle != NULL);
    handle->ID = POOL_ID;
    *handleOut = (OSHandle_t) { .ID = POOL_ID, .Type = OSHANDLE_SHM, .Payload = handle };
    g_memory.Options = token->Options;
    g_memory.Attachments++;
    return OS_EOK;
}

oserr_t
SHMMap(OSHandle_t* handle, size_t offset, size_t length, unsigned int flags)
{
    SHMHandle_t* attachment = handle->Payload;
    oserr_t      status = HostTokenCheckMap(&g_memory.Options, offset, length, flags);

    CHECK(attachment->Buffer == NULL && offset == 0);
    if (status != OS_EOK) {
        return status;
    }
    if (g_case->Fault == FAULT_MAP) {
        return OS_EOOM;
    }
    attachment->Buffer = g_memory.Bytes;
    attachment->Length = length;
    return OS_EOK;
}

void*
SHMBuffer(OSHandle_t* handle)
{
    return ((SHMHandle_t*)handle->Payload)->Buffer;
}

size_t
SHMBufferLength(OSHandle_t* handle)
{
    return ((SHMHandle_t*)handle->Payload)->Length;
}

oserr_t
SHMRelease(OSHandle_t* handle)
{
    CHECK(handle->Payload != NULL);
    if (handle->ID == POOL_ID) {
        Step("pool");
        // a slow draw job goes on when the pool is gone, so this comes first
        if (g_textures != 0) {
            Fail("the draw job still has %i textures when their pool is freed", g_textures);
        }
        pthread_mutex_lock(&g_lock);
        g_memory.Attachments--;
        pthread_cond_broadcast(&g_changed);
        pthread_mutex_unlock(&g_lock);
    }
    else {
        Step("memory");
        g_memory.IsReleased = 1;
    }

    // a pool that is left keeps the memory
    if (g_memory.IsReleased && g_memory.Attachments == 0) {
        free(g_memory.Bytes);
        g_memory.Bytes = NULL;
    }
    free(handle->Payload);
    memset(handle, 0, sizeof(*handle));
    return OS_EOK;
}

int
OsErrToErrNoCode(oserr_t status)
{
    (void)status;
    return EIO;
}

// ---------------------------------------------------------------------------------------------
// gracht. One client opens a session of the real entry, and nobody else is connected.

oserr_t
OSHandleRelease(struct OSHandle* handle)
{
    return HostRelease(handle);
}

int
gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
#if defined(TEST_ENTRY) || defined(TEST_QUEUE)
    Fail("the protocol %u was registered", protocol->id);
#endif
    CHECK((void*)server == &g_runtimeServer);
    if (vioarr_engine_x_maximum() == 0) {
        Fail("the protocol %s was registered before the screen works", protocol->name);
    }
    pthread_mutex_lock(&g_lock);
    g_protocols++;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void
gracht_server_unregister_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    (void)protocol;
    CHECK((void*)server == &g_runtimeServer);
    pthread_mutex_lock(&g_lock);
    g_protocols--;
    pthread_mutex_unlock(&g_lock);
}

int
gracht_server_register_client(const struct gracht_message* message)
{
    CHECK((void*)message->server == &g_runtimeServer && message->client == CLIENT);
    return 0;
}

const struct gracht_security_context*
gracht_server_get_security_context(const struct gracht_message* message)
{
    return message->security.source != GRACHT_SECURITY_NONE && message->security.principal != 0 ? &message->security : NULL;
}

int
gracht_server_get_buffer(gracht_server_t* server, gracht_buffer_t* buffer)
{
    static _Thread_local char data[4096];

    CHECK((void*)server == &g_runtimeServer);
    memset(buffer, 0, sizeof(*buffer));
    buffer->data  = data;
    buffer->limit = sizeof(data);
    return 0;
}

int
gracht_server_send_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* buffer, unsigned int flags)
{
    (void)buffer;
    (void)flags;
    CHECK((void*)server == &g_runtimeServer);
    if (client == CLIENT) {
        return 0;
    }
    CHECK(client == -1);
    errno = ENOENT;
    return -1;
}

int
gracht_server_respond(struct gracht_message* message, gracht_buffer_t* buffer)
{
    // the status and the handle of the server follow the header of the message
    uint32_t answer[2];

    CHECK(message->client == CLIENT && buffer->index >= GRACHT_MESSAGE_HEADER_SIZE + sizeof(answer));
    memcpy(&answer[0], &buffer->data[GRACHT_MESSAGE_HEADER_SIZE], sizeof(answer));
    CHECK(answer[0] == OS_EOK && answer[1] == SERVER_HANDLE);
    return 0;
}

int
gracht_server_broadcast_event(gracht_server_t* server, gracht_buffer_t* buffer, unsigned int flags)
{
    (void)buffer;
    (void)flags;
    CHECK((void*)server == &g_runtimeServer);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// The display session of the screen

vioarr_display_t*
vioarr_display_open(void)
{
    return (vioarr_display_t*)&g_runtimeServer;
}

void
vioarr_display_close(vioarr_display_t* display)
{
    if (display != NULL) {
        Step("close-session");
    }
}

int
vioarr_display_mode_count(vioarr_display_t* display)
{
    (void)display;
    return 0;
}

const vioarr_display_mode_t*
vioarr_display_mode(vioarr_display_t* display, int index)
{
    (void)display;
    (void)index;
    return NULL;
}

const vioarr_display_mode_t*
vioarr_display_find_mode(vioarr_display_t* display, int width, int height)
{
    static vioarr_display_mode_t mode = { .refresh_rate = 60000U };

    CHECK(display != NULL && width == g_case->Width && height == g_case->Height);
    return &mode;
}

// ---------------------------------------------------------------------------------------------
// EGL. The window is a pbuffer.

EGLBoolean __real_eglChooseConfig(EGLDisplay display, const EGLint* attributes, EGLConfig* configs, EGLint size,
    EGLint* count);
EGLBoolean __real_eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor);
EGLBoolean __real_eglTerminate(EGLDisplay display);
EGLint     __real_eglGetError(void);

static EGLint g_eglError = EGL_SUCCESS;

EGLDisplay
__wrap_eglGetDisplay(EGLNativeDisplayType native)
{
    return eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, native, NULL);
}

EGLBoolean
__wrap_eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor)
{
    if (g_case->Fault == FAULT_START) {
        g_eglError = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    return __real_eglInitialize(display, major, minor);
}

EGLint
__wrap_eglGetError(void)
{
    EGLint error = g_eglError;

    g_eglError = EGL_SUCCESS;
    return error != EGL_SUCCESS ? error : __real_eglGetError();
}

EGLBoolean
__wrap_eglChooseConfig(EGLDisplay display, const EGLint* attributes, EGLConfig* configs, EGLint size, EGLint* count)
{
    EGLint changed[32];
    int    i;

    for (i = 0; attributes[i] != EGL_NONE; i += 2) {
        CHECK(i < 30);
        changed[i]     = attributes[i];
        changed[i + 1] = attributes[i] == EGL_SURFACE_TYPE ? EGL_PBUFFER_BIT : attributes[i + 1];
    }
    changed[i] = EGL_NONE;
    return __real_eglChooseConfig(display, changed, configs, size, count);
}

EGLSurface
__wrap_eglCreateWindowSurface(EGLDisplay display, EGLConfig config, EGLNativeWindowType window,
    const EGLint* attributes)
{
    const EGLint size[] = { EGL_WIDTH, g_case->Width, EGL_HEIGHT, g_case->Height, EGL_NONE };

    (void)window;
    (void)attributes;
    return eglCreatePbufferSurface(display, config, size);
}

/** Takes a copy of the frame, as the display would. */
EGLBoolean
__wrap_eglSwapBuffers(EGLDisplay display, EGLSurface surface)
{
    size_t   bytes = (size_t)g_case->Width * (size_t)g_case->Height * 4;
    uint8_t* frame;

    (void)display;
    (void)surface;
    pthread_mutex_lock(&g_lock);
    if (g_case->LostAfter != NEVER && g_sleeps >= g_case->LostAfter) {
        if (g_lostShow == LOST_SHOW_WANTED) {
            g_lostShow = LOST_SHOW_STARTED;
            pthread_cond_broadcast(&g_changed);
        }
        while (g_lostShow == LOST_SHOW_STARTED) {
            pthread_cond_wait(&g_changed, &g_lock);
        }
        pthread_mutex_unlock(&g_lock);
        g_eglError = EGL_BAD_NATIVE_WINDOW;
        return EGL_FALSE;
    }
    pthread_mutex_unlock(&g_lock);

    frame = malloc(bytes);
    CHECK(frame != NULL);
    glReadPixels(0, 0, g_case->Width, g_case->Height, GL_RGBA, GL_UNSIGNED_BYTE, frame);
    CHECK(glGetError() == GL_NO_ERROR);

    pthread_mutex_lock(&g_lock);
    free(g_screen);
    g_screen = frame;
    g_swaps++;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    return EGL_TRUE;
}

EGLBoolean
__wrap_eglTerminate(EGLDisplay display)
{
    // every object was freed while there was a context
    if (g_objects != 0) {
        Fail("%i GL objects are left when the display is closed", g_objects);
    }
    Step("terminate");
    return __real_eglTerminate(display);
}

void __real_vioarr_screen_destroy(vioarr_screen_t* screen);

void
__wrap_vioarr_screen_destroy(vioarr_screen_t* screen)
{
    Step("screen");
    __real_vioarr_screen_destroy(screen);
}

// ---------------------------------------------------------------------------------------------
// The buffers. The entry has each buffer that it made, and a surface uses its buffer until the picture is
// in the texture. Both are counted, as the leak check does not see what the window list still has.

int __real_vioarr_buffer_create(uint32_t id, vioarr_memory_pool_t* pool, int index, int width, int height, int stride,
    enum wm_pixel_format format, unsigned int flags, vioarr_buffer_t** bufferOut);

int
__wrap_vioarr_buffer_create(uint32_t id, vioarr_memory_pool_t* pool, int index, int width, int height, int stride,
    enum wm_pixel_format format, unsigned int flags, vioarr_buffer_t** bufferOut)
{
    int status = __real_vioarr_buffer_create(id, pool, index, width, height, stride, format, flags, bufferOut);

    g_buffers += status == 0;
    return status;
}

void __real_vioarr_buffer_begin_use(vioarr_buffer_t* buffer);

void
__wrap_vioarr_buffer_begin_use(vioarr_buffer_t* buffer)
{
    g_buffers++;
    __real_vioarr_buffer_begin_use(buffer);
}

void __real_vioarr_buffer_end_use(vioarr_buffer_t* buffer, int client);

void
__wrap_vioarr_buffer_end_use(vioarr_buffer_t* buffer, int client)
{
    g_buffers--;
    __real_vioarr_buffer_end_use(buffer, client);
}

void __real_vioarr_buffer_destroy(vioarr_buffer_t* buffer);

void
__wrap_vioarr_buffer_destroy(vioarr_buffer_t* buffer)
{
    g_buffers -= buffer != NULL;
    __real_vioarr_buffer_destroy(buffer);
}

// ---------------------------------------------------------------------------------------------
// The objects of GL

static void
CountObjects(const char* call, int count)
{
    if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
        Fail("%s was called without a context", call);
    }
    g_objects += count;
}

#define GENERATE(name) \
    void __real_##name(GLsizei count, GLuint* ids); \
    void __wrap_##name(GLsizei count, GLuint* ids) \
    { \
        CountObjects(#name, count); \
        __real_##name(count, ids); \
    }
#define DELETE(name) \
    void __real_##name(GLsizei count, const GLuint* ids); \
    void __wrap_##name(GLsizei count, const GLuint* ids) \
    { \
        for (GLsizei i = 0; i < count; i++) { \
            CountObjects(#name, ids[i] != 0 ? -1 : 0); \
        } \
        __real_##name(count, ids); \
    }
#define DELETE_ONE(name) \
    void __real_##name(GLuint id); \
    void __wrap_##name(GLuint id) \
    { \
        CountObjects(#name, id != 0 ? -1 : 0); \
        __real_##name(id); \
    }

void __real_glGenTextures(GLsizei count, GLuint* ids);
void
__wrap_glGenTextures(GLsizei count, GLuint* ids)
{
    CountObjects("glGenTextures", count);
    g_textures += count;
    __real_glGenTextures(count, ids);
}

void __real_glDeleteTextures(GLsizei count, const GLuint* ids);
void
__wrap_glDeleteTextures(GLsizei count, const GLuint* ids)
{
    for (GLsizei i = 0; i < count; i++) {
        CountObjects("glDeleteTextures", ids[i] != 0 ? -1 : 0);
        g_textures -= ids[i] != 0;
    }
    __real_glDeleteTextures(count, ids);
}

GENERATE(glGenBuffers)
GENERATE(glGenVertexArrays)
DELETE(glDeleteBuffers)
DELETE(glDeleteVertexArrays)
DELETE_ONE(glDeleteShader)
DELETE_ONE(glDeleteProgram)

GLuint __real_glCreateShader(GLenum type);
GLuint
__wrap_glCreateShader(GLenum type)
{
    CountObjects("glCreateShader", 1);
    return __real_glCreateShader(type);
}

GLuint __real_glCreateProgram(void);
GLuint
__wrap_glCreateProgram(void)
{
    CountObjects("glCreateProgram", 1);
    return __real_glCreateProgram();
}

// ---------------------------------------------------------------------------------------------
// The cases

// After a stop the scene is freed first, and after a lost screen the screen is.
#define SCENE_FIRST  "pool memory screen terminate close-session last-line exit"
#define SCREEN_FIRST "screen terminate close-session pool memory last-line exit"
#define NO_SCENE     "screen terminate close-session last-line exit"

static const struct TestCase g_cases[] = {
#if defined(TEST_ENTRY)
    { "scene", 1280, 720, FAULT_NONE, NEVER, 0, SCENE_FIRST, "PASS after" },
    { "scene-smallest", 640, 480, FAULT_NONE, NEVER, 0, SCENE_FIRST, "PASS after" },
    { "scene-odd-size", 1366, 769, FAULT_NONE, NEVER, 0, SCENE_FIRST, "PASS after" },
    { "lost-at-place-1", 640, 480, FAULT_NONE, 1, 1, SCREEN_FIRST, "frames, the screen was lost" },
    { "lost-at-place-2", 640, 480, FAULT_NONE, 2, 1, SCREEN_FIRST, "frames, the screen was lost" },
    { "small-screen", 639, 480, FAULT_NONE, NEVER, 1, NO_SCENE, "the screen is smaller than 640 x 480" },
    { "low-screen", 640, 479, FAULT_NONE, NEVER, 1, NO_SCENE, "the screen is smaller than 640 x 480" },
    { "start-fails", 640, 480, FAULT_START, NEVER, 1, "last-line exit", "the server did not start" },
    { "memory-fails", 640, 480, FAULT_MEMORY, NEVER, 1, NO_SCENE, "shared memory could not be made" },
    { "attach-fails", 640, 480, FAULT_ATTACH, NEVER, 1,
      "memory screen terminate close-session last-line exit", "the server did not take the memory" },
    { "map-fails", 640, 480, FAULT_MAP, NEVER, 1, SCENE_FIRST, "the server did not take the memory" },
    { "sleep-fails", 640, 480, FAULT_SLEEP, NEVER, 1, SCENE_FIRST, "the wait at place 1 failed" }
#elif defined(TEST_QUEUE)
    { "queued-at-the-stop", 640, 480, FAULT_NONE, NEVER, 0, "screen terminate close-session pool memory exit",
      "[vioarr_engine] ended after" },
    { "queued-at-the-loss", 640, 480, FAULT_NONE, 1, 1, "screen terminate close-session pool memory exit",
      "[vioarr_engine] the screen is lost" }
#else
    { "black", 640, 480, FAULT_NONE, 1, 1, "screen terminate close-session exit",
      "[vioarr] the server ends after 1 frames: the screen is lost" },
    { "server-start-fails", 640, 480, FAULT_START, NEVER, 1, "exit",
      "[vioarr] the server ends after 0 frames: it did not start" }
#endif
};

#if defined(TEST_QUEUE)
#define SURFACE_SIZE  64
#define SURFACE_BYTES (SURFACE_SIZE * SURFACE_SIZE * 4)

/** Destroys the surface while the show that loses the window goes on, so no frame comes any more. */
static void
DestroyDuringLostShow(vioarr_surface_t* surface)
{
    pthread_mutex_lock(&g_lock);
    g_sleeps   = g_case->LostAfter;
    g_lostShow = LOST_SHOW_WANTED;
    pthread_mutex_unlock(&g_lock);

    vioarr_engine_request_redraw();
    pthread_mutex_lock(&g_lock);
    while (g_lostShow != LOST_SHOW_STARTED) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);

    vioarr_state_lock();
    vioarr_surface_destroy(surface);
    vioarr_state_unlock();
    pthread_mutex_lock(&g_lock);
    g_lostShow = LOST_SHOW_ENDS;
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_lock);
    CHECK(vioarr_server_wait() == VIOARR_ENGINE_SCREEN_LOST);
}

/** Destroys the surface and stops the server before the draw job sees the request for a frame. */
static void
DestroyBeforeStop(vioarr_surface_t* surface)
{
    pthread_mutex_lock(&g_lock);
    SlowDrawJob();
    pthread_mutex_unlock(&g_lock);
    vioarr_state_lock();
    vioarr_surface_destroy(surface);
    vioarr_state_unlock();
}

/** The entry that ends the server while a surface waits for the draw job. */
static void
QueueJob(void* argument, void* cancellationToken)
{
    SHM_t                  shm = {
        .Flags = SHM_COMMIT | SHM_CLEAN, .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE, .Size = SURFACE_BYTES
    };
    GrantTokenOptions_t    options = {
        .ResourceType = GrantTokenResourceTypeSHM, .TargetType = GrantTokenTargetTypeAny,
        .TargetGlobalHandleID = UUID_INVALID, .Scope = GrantTokenScopeRead,
        .Data.SHM.Length = SURFACE_BYTES, .Flags = GrantTokenFlagsSingleUse
    };
    OSHandle_t             memory;
    GrantToken_t           token;
    struct sys_grant_token wireToken;
    vioarr_memory_pool_t*  pool;
    vioarr_buffer_t*       buffer;
    vioarr_surface_t*      surface;

    (void)cancellationToken;
    CHECK(vioarr_server_start(argument) == 0);
    CHECK(SHMCreate(&shm, &memory) == OS_EOK);
    CHECK(OSGrantTokenCreate(memory.ID, &options, &token) == OS_EOK);
    CHECK(__ToSysGrantToken(&token, &wireToken) == OS_EOK);

    vioarr_state_lock();
    CHECK(vioarr_memory_create_pool(&wireToken, NULL, &pool) == 0);
    CHECK(vioarr_buffer_create(2, pool, 0, SURFACE_SIZE, SURFACE_SIZE, SURFACE_SIZE * 4, WM_PIXEL_FORMAT_X8R8G8B8, 0,
        &buffer) == 0);
    CHECK(vioarr_surface_create(-1, 3, vioarr_objects_find_server_object(0x80000000U,
        WM_OBJECT_TYPE_SCREEN), 0, 0, SURFACE_SIZE, SURFACE_SIZE,
        &surface) == 0);
    vioarr_surface_set_buffer(surface, buffer);
    vioarr_surface_commit(surface);
    vioarr_manager_register_surface(surface);
    vioarr_state_unlock();
    CHECK(vioarr_engine_sync() == 0);
    CHECK(g_textures == 1 && g_buffers == 1);

    if (g_case->LostAfter != NEVER) {
        DestroyDuringLostShow(surface);
    }
    else {
        DestroyBeforeStop(surface);
    }
    (void)vioarr_server_stop();

    // only the reference of this job is left
    CHECK(g_textures == 0);
    vioarr_buffer_destroy(buffer);
    vioarr_memory_destroy_pool(pool);
    CHECK(SHMRelease(&memory) == OS_EOK);
    server_exit(g_case->ExitCode);
}

void
ServiceInitialize(struct ServiceStartupOptions* options)
{
    CHECK(usched_job_queue(QueueJob, options->Server) != UUID_INVALID);
}
#elif !defined(TEST_ENTRY)
/** The real server shows black until a client has a window. This one opens a session, and the screen is lost. */
static void
TakeBlackPicture(void)
{
    struct gracht_message message = {
        .server = (gracht_server_t*)&g_runtimeServer, .client = CLIENT,
        .security = { .source = GRACHT_SECURITY_KERNEL, .principal = PRINCIPAL }
    };

    pthread_mutex_lock(&g_lock);
    while ((g_swaps == 0 || g_protocols != PROTOCOLS) && g_exitCode == NEVER) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    if (g_exitCode == NEVER) {
        wm_core_open_invocation(&message);
        vioarr_state_lock();
        CHECK(vioarr_session_find(CLIENT, PRINCIPAL) != NULL);
        vioarr_state_unlock();
    }

    pthread_mutex_lock(&g_lock);
    if (g_swaps != 0) {
        WritePicture(1);
    }
    g_sleeps = 1;
    pthread_mutex_unlock(&g_lock);
    vioarr_engine_request_redraw();
}
#endif

int
main(int argc, char** argv)
{
    struct ServiceStartupOptions options = { .Server = (gracht_server_t*)&g_runtimeServer, .ServerHandle = SERVER_HANDLE };
    const char*                  line;

    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            printf("%s %i %i\n", g_cases[i].Name, g_cases[i].Width, g_cases[i].Height);
        }
        else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_case = &g_cases[i];
        }
    }
    if (g_case == NULL) {
        return argc < 2 ? 0 : 2;
    }

    ServiceInitialize(&options);
    options = (struct ServiceStartupOptions) { 0 };
#if !defined(TEST_ENTRY) && !defined(TEST_QUEUE)
    if (g_case->Fault == FAULT_NONE) {
        TakeBlackPicture();
    }
#endif

    pthread_mutex_lock(&g_lock);
    while (g_exitCode == NEVER) {
        pthread_cond_wait(&g_changed, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    CHECK(pthread_join(g_entryThread, NULL) == 0);
    free(g_screen);
    g_screen = NULL;

    if (g_exitCode != g_case->ExitCode) {
        Fail("the exit code is %i, expected %i", g_exitCode, g_case->ExitCode);
    }
    if (strcmp(g_steps, g_case->Steps) != 0) {
        Fail("the steps of the end must be: %s", g_case->Steps);
    }
    line = strstr(g_log, g_case->Log);
    if (line == NULL || strstr(line + 1, g_case->Log) != NULL) {
        Fail("the log must have once: %s", g_case->Log);
    }
    if (g_case->ExitCode == 0 && g_errors != 0) {
        Fail("the server logged %i errors", g_errors);
    }
    if (g_case->Fault == FAULT_START && g_entryLines > 1) {
        Fail("the entry did something after the failed start");
    }
    if (g_buffers != 0) {
        Fail("%i references to buffers are left", g_buffers);
    }
    if (g_drawJobs != 0) {
        Fail("nobody joined the draw job");
    }
    if (g_protocols != 0 || g_cleanupJobs != 0 || vioarr_session_first() != NULL) {
        Fail("clients can still come after the end");
    }
    CHECK(g_host.Queue != HOST_OBJECT_LIVE && g_host.Registration != HOST_OBJECT_LIVE);
    CHECK(vioarr_engine_frame_count() == (unsigned int)g_swaps);
    CHECK(g_memory.Bytes == NULL && g_memory.Attachments == 0 && g_objects == 0);
    printf("PASS %s\n", g_case->Name);
    return 0;
}
