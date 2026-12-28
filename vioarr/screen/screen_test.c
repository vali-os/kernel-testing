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
 * Runs the EGL screen of the Vioarr server on the machine of the EGL platform tests
 * (testing/egl-window), for screen_test.py.
 *
 * Mesa's EGL, its platform vali, the display client and the display service are the real ones.
 * The driver, the clock and the display are those of the machine. This file stands in for the
 * renderer, the object table and the contract of the server, and for the one GL call of the
 * screen.
 *
 * The display session of the screen has a connection of its own to the same service, as the
 * runtime of a Vali service has. So the service refuses what it refuses to any client. This file
 * stands in for the runtime, which reads that connection only while a call waits, and for the
 * device manager. An event handler that waits is a failure.
 *
 * The linker sends the EGL calls of the screen and the display calls here first. They are noted, so a case can compare
 * their order, and a case can let one of them fail. Each case is a run of its own. The name of
 * the case is the only argument.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <os/services/lookup.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dri_frontend.h"
#include "machine.h"
#include "ctt_display_service_server.h"
#include "private.h"
#include "sys_device_service_client.h"
#include "vali_display_internal.h"
#include "vioarr_objects.h"
#include "vioarr_region.h"
#include "vioarr_renderer.h"
#include "vioarr_screen.h"
#include "wm_screen_service_server.h"

#define CHECK(condition) __Check((condition), #condition, __LINE__)

#define SCREEN_ID       0x80000001U
#define CLIENT          7
#define MODE_WIDTH      100U
#define MODE_HEIGHT     20U
#define MODE_RATE       59940U

// The device manager, and the handles of the display driver and of another one. The host has one
// connection, so the numbers are only compared.
#define DEVICE_MANAGER 31U
#define DISPLAY_DRIVER 41U
#define OTHER_DRIVER   42U

// Turns of the message loop that a call may take. The service answers in the first one.
#define LOOP_TURNS 100U

// The longest time that a call of the server may wait.
#define LONGEST_WAIT_MS 15000U

struct vioarr_renderer {
    vioarr_screen_t* Screen;
    int              Scale;
};

/**
 * A call that fails.
 * Call: The name it is noted with, or NULL.
 * Error: What eglGetError gives after it.
 * Times: How many of them fail.
 * Runs: Whether the call does its work all the same, and only its answer is a failure.
 */
struct Fault {
    const char* Call;
    EGLint      Error;
    unsigned    Times;
    bool        Runs;
};

/** What goes wrong with a call of the display session. */
enum CallFault {
    CALL_FAULT_NONE,
    CALL_FAULT_SEND,       // the message is not sent
    CALL_FAULT_WAIT,       // no answer comes in time
    CALL_FAULT_UNANSWERED, // the wait ends without an error, and there is no answer
    CALL_FAULT_RESULT      // the answer can not be read
};

/** Where the client stands with the device manager, which sends events only to a client it knows. */
enum DeviceManagerState {
    DEVICE_MANAGER_UNKNOWN_CLIENT,
    DEVICE_MANAGER_SUBSCRIBED,
    DEVICE_MANAGER_ASKED
};

struct ModeEvent {
    int Attributes;
    int Width;
    int Height;
    int Rate;
};

static const char*  g_caseName;
static struct Fault g_fault;
static EGLint       g_faultError = EGL_SUCCESS;
static bool         g_noConfig;
static EGLint       g_windowHeight = -1;
static bool         g_rendererFails;
static bool         g_objectFails;
static unsigned     g_lateDriver;
static char         g_calls[1024];
static char         g_log[8192];
static unsigned     g_swaps;
static bool         g_noRendererName;

static struct DisplayTestPeer                 g_runtime;
static bool                                   g_inHandler;
static bool                                   g_searchLockHeld;
static struct timespec                        g_searchLimit;
static enum DeviceManagerState                g_deviceManager;
static const struct sys_device_client_events* g_deviceEvents;
static oserr_t                                g_deviceManagerStatus;
static bool                                   g_noDisplayDriver;
static bool                                   g_deviceSubscribeFails;
static bool                                   g_deviceAskFails;
static const char*                            g_faultyCall;
static enum CallFault                         g_callFault;
static enum CallFault                         g_waitFault;
static struct gracht_message_context          g_lateCall; // a copy of the call whose answer comes too late
static void                                   (*g_beforeSession)(void);
static bool                                   g_caseCalls;

// How many sessions must have ended only because the kernel reported their handles. A session that
// was closed ended before that.
static unsigned g_endedByHandle;

static struct ModeEvent g_modes[4];
static int              g_modeEvents;

static void
__Fail(const char* format, ...)
{
    va_list arguments;

    printf("FAIL %s: ", g_caseName);
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\nlog:\n%s", g_log);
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

// ---------------------------------------------------------------------------------------------
// The log and the calls

int
screen_log(FILE* stream, const char* format, ...)
{
    size_t  length = strlen(g_log);
    va_list arguments;

    (void)stream;
    va_start(arguments, format);
    vsnprintf(&g_log[length], sizeof(g_log) - length, format, arguments);
    va_end(arguments);
    return 0;
}

static unsigned
__CountInLog(const char* text)
{
    unsigned count = 0;

    for (const char* at = g_log; (at = strstr(at, text)) != NULL; at++) {
        count++;
    }
    return count;
}

static void
__Note(const char* call)
{
    CHECK(strlen(g_calls) + strlen(call) + 2U < sizeof(g_calls));
    if (g_calls[0] != '\0') {
        strcat(g_calls, " ");
    }
    strcat(g_calls, call);
}

static void
__ExpectCalls(const char* expected, int line)
{
    if (strcmp(g_calls, expected) != 0) {
        __Fail("line %i: the calls were \"%s\", expected \"%s\"", line, g_calls, expected);
    }
    g_calls[0] = '\0';
}
#define EXPECT_CALLS(expected) __ExpectCalls((expected), __LINE__)

/**
 * Notes a call and tells whether it must fail.
 */
static bool
__Fails(const char* note)
{
    __Note(note);
    if (g_fault.Call == NULL || strcmp(g_fault.Call, note) != 0) {
        return false;
    }
    if (g_fault.Times == 0) {
        return false;
    }
    g_fault.Times--;
    g_faultError = g_fault.Error;
    return true;
}

EGLint __real_eglGetError(void);

/** The error of a call that failed here comes before one of the real EGL. It is given once. */
EGLint
__wrap_eglGetError(void)
{
    EGLint error = g_faultError;

    g_faultError = EGL_SUCCESS;
    return error != EGL_SUCCESS ? error : __real_eglGetError();
}

EGLDisplay __real_eglGetDisplay(EGLNativeDisplayType native);

EGLDisplay
__wrap_eglGetDisplay(EGLNativeDisplayType native)
{
    return __Fails("display") ? EGL_NO_DISPLAY : __real_eglGetDisplay(native);
}

EGLBoolean __real_eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor);

EGLBoolean
__wrap_eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor)
{
    bool fails = __Fails("initialize");

    // the driver comes up before this try
    if (g_lateDriver != 0 && --g_lateDriver == 0) {
        g_machine.Graphics = OS_EOK;
    }
    return fails ? EGL_FALSE : __real_eglInitialize(display, major, minor);
}

EGLBoolean __real_eglBindAPI(EGLenum api);

EGLBoolean
__wrap_eglBindAPI(EGLenum api)
{
    return __Fails("api") ? EGL_FALSE : __real_eglBindAPI(api);
}

EGLBoolean __real_eglChooseConfig(EGLDisplay display, const EGLint* attributes, EGLConfig* configs, EGLint size,
    EGLint* count);

EGLBoolean
__wrap_eglChooseConfig(EGLDisplay display, const EGLint* attributes, EGLConfig* configs, EGLint size, EGLint* count)
{
    if (__Fails("config")) {
        return EGL_FALSE;
    }
    if (g_noConfig) {
        *count = 0;
        return EGL_TRUE;
    }
    return __real_eglChooseConfig(display, attributes, configs, size, count);
}

EGLContext __real_eglCreateContext(EGLDisplay display, EGLConfig config, EGLContext share, const EGLint* attributes);

EGLContext
__wrap_eglCreateContext(EGLDisplay display, EGLConfig config, EGLContext share, const EGLint* attributes)
{
    EGLint value = 0;

    if (__Fails("context")) {
        return EGL_NO_CONTEXT;
    }
    // the canvas has 8 bits for a colour and shaders for OpenGL ES 3.0
    CHECK(eglGetConfigAttrib(display, config, EGL_RENDERABLE_TYPE, &value) && (value & EGL_OPENGL_ES3_BIT));
    CHECK(eglGetConfigAttrib(display, config, EGL_SURFACE_TYPE, &value) && (value & EGL_WINDOW_BIT));
    CHECK(eglGetConfigAttrib(display, config, EGL_RED_SIZE, &value) && value == 8);
    CHECK(eglGetConfigAttrib(display, config, EGL_GREEN_SIZE, &value) && value == 8);
    CHECK(eglGetConfigAttrib(display, config, EGL_BLUE_SIZE, &value) && value == 8);
    return __real_eglCreateContext(display, config, share, attributes);
}

EGLSurface __real_eglCreateWindowSurface(EGLDisplay display, EGLConfig config, EGLNativeWindowType window,
    const EGLint* attributes);

EGLSurface
__wrap_eglCreateWindowSurface(EGLDisplay display, EGLConfig config, EGLNativeWindowType window,
    const EGLint* attributes)
{
    if (__Fails("window")) {
        return EGL_NO_SURFACE;
    }
    return __real_eglCreateWindowSurface(display, config, window, attributes);
}

EGLBoolean __real_eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint* value);

EGLBoolean
__wrap_eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint* value)
{
    if (__Fails(attribute == EGL_WIDTH ? "width" : "height")) {
        return EGL_FALSE;
    }
    if (attribute == EGL_HEIGHT && g_windowHeight >= 0) {
        *value = g_windowHeight;
        return EGL_TRUE;
    }
    return __real_eglQuerySurface(display, surface, attribute, value);
}

EGLBoolean __real_eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context);

EGLBoolean
__wrap_eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context)
{
    bool fails = __Fails(context == EGL_NO_CONTEXT ? "release" : "current");

    CHECK(draw == read && (context == EGL_NO_CONTEXT) == (draw == EGL_NO_SURFACE));
    if (fails && !g_fault.Runs) {
        return EGL_FALSE;
    }
    CHECK(__real_eglMakeCurrent(display, draw, read, context));
    return fails ? EGL_FALSE : EGL_TRUE;
}

EGLBoolean __real_eglSwapBuffers(EGLDisplay display, EGLSurface surface);

EGLBoolean
__wrap_eglSwapBuffers(EGLDisplay display, EGLSurface surface)
{
    g_swaps++;
    return __Fails("swap") ? EGL_FALSE : __real_eglSwapBuffers(display, surface);
}

#define WRAP_END(call, note, type)                                       \
    EGLBoolean __real_##call(EGLDisplay display, type object);           \
    EGLBoolean __wrap_##call(EGLDisplay display, type object)            \
    {                                                                    \
        bool fails = __Fails(note);                               \
        CHECK(eglGetCurrentContext() == EGL_NO_CONTEXT);                 \
        CHECK(__real_##call(display, object));                           \
        return fails ? EGL_FALSE : EGL_TRUE;                             \
    }

WRAP_END(eglDestroySurface, "destroy-window", EGLSurface)
WRAP_END(eglDestroyContext, "destroy-context", EGLContext)

EGLBoolean __real_eglTerminate(EGLDisplay display);

EGLBoolean
__wrap_eglTerminate(EGLDisplay display)
{
    bool fails = __Fails("terminate");

    CHECK(__real_eglTerminate(display));
    return fails ? EGL_FALSE : EGL_TRUE;
}

const GLubyte* GL_APIENTRY
glGetString(GLenum name)
{
    CHECK(name == GL_RENDERER && eglGetCurrentContext() != EGL_NO_CONTEXT);
    if (g_noRendererName) {
        return NULL;
    }
    return (const GLubyte*)"the stand-in";
}

// ---------------------------------------------------------------------------------------------
// The renderer, the object table and the contract

vioarr_renderer_t*
vioarr_renderer_create(vioarr_screen_t* screen, int width, int height)
{
    vioarr_renderer_t* renderer;

    __Note("renderer");
    CHECK(eglGetCurrentContext() != EGL_NO_CONTEXT);
    CHECK(eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE);
    CHECK(width == vioarr_region_width(vioarr_screen_region(screen)));
    CHECK(height == vioarr_region_height(vioarr_screen_region(screen)));
    if (g_rendererFails) {
        return NULL;
    }
    renderer = calloc(1, sizeof(*renderer));
    CHECK(renderer != NULL);
    renderer->Screen = screen;
    renderer->Scale  = 1;
    return renderer;
}

void
vioarr_renderer_destroy(vioarr_renderer_t* renderer)
{
    if (renderer == NULL) {
        return;
    }
    __Note("destroy-renderer");
    if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
        __Fail("the renderer is destroyed without a context");
    }
    free(renderer);
}

void
vioarr_renderer_set_scale(vioarr_renderer_t* renderer, int scale)
{
    renderer->Scale = scale;
}

int
vioarr_renderer_scale(vioarr_renderer_t* renderer)
{
    return renderer->Scale;
}

// The state lock of the server. Everything here runs on one thread.
static int g_stateLocked;

void
vioarr_state_lock(void)
{
    CHECK(!g_stateLocked);
    g_stateLocked = 1;
}

void
vioarr_state_unlock(void)
{
    CHECK(g_stateLocked);
    g_stateLocked = 0;
}

uint32_t
vioarr_objects_create_server_object(void* object, enum wm_object_type type)
{
    __Note("register");
    CHECK(g_stateLocked);
    CHECK(type == WM_OBJECT_TYPE_SCREEN && vioarr_screen_renderer(object) != NULL);
    return g_objectFails ? 0 : SCREEN_ID;
}

void
vioarr_objects_remove_server_object(uint32_t id)
{
    __Note("unregister");
    CHECK(g_stateLocked && id == SCREEN_ID);
}

gracht_server_t*
vioarr_get_server_handle(void)
{
    return NULL;
}

int
wm_screen_event_mode_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id,
    const enum wm_mode_attributes attributes, const int resolutionX, const int resolutionY, const int refreshRate)
{
    (void)server;
    CHECK(client == CLIENT && id == SCREEN_ID && g_modeEvents < 4);
    g_modes[g_modeEvents++] = (struct ModeEvent) { (int)attributes, resolutionX, resolutionY, refreshRate };
    return 0;
}

static void
__CheckMode(int index, int attributes, int width, int height, int rate, int line)
{
    const struct ModeEvent* mode = &g_modes[index];

    if (index >= g_modeEvents || mode->Attributes != attributes || mode->Width != width || mode->Height != height ||
        mode->Rate != rate) {
        __Fail("line %i: mode %i of %i is %i x %i at %i, attributes %i", line, index, g_modeEvents, mode->Width,
            mode->Height, mode->Rate, mode->Attributes);
    }
}
#define CHECK_MODE(index, attributes, width, height, rate) \
    __CheckMode((index), (attributes), (width), (height), (rate), __LINE__)
#define CURRENT   WM_MODE_ATTRIBUTES_CURRENT
#define PREFERRED WM_MODE_ATTRIBUTES_PREFERRED

// ---------------------------------------------------------------------------------------------
// The runtime: its connection, and the job that reads it

gracht_client_t*
GetGrachtClient(void)
{
    return g_runtime.Client;
}

/** The connection of Mesa, for the fault that uses it. */
gracht_client_t*
screen_mesa_client(void)
{
    return g_machine.Client->client;
}

/** Handles the messages of the runtime's connection. The handlers run in here. */
static void
__RunMessageLoop(void)
{
    CHECK(!g_searchLockHeld);
    g_inHandler = true;
    while (gracht_client_wait_message(g_runtime.Client, NULL, 0) == 0) {
    }
    g_inHandler = false;
}

int __real_gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context,
    unsigned int flags, uint32_t timeoutMs);

int
__wrap_gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context,
    unsigned int flags, uint32_t timeoutMs)
{
    enum CallFault fault = g_waitFault;

    if (client != g_runtime.Client) {
        if (flags & GRACHT_AWAIT_ASYNC) {
            __Fail("the display session uses the connection of Mesa");
        }
        return __real_gracht_client_await_timeout(client, context, flags, timeoutMs);
    }
    if (g_inHandler) {
        __Fail("an event handler waits");
    }

    // the message loop reads the connection, so the call must not read it itself
    CHECK(flags == GRACHT_AWAIT_ASYNC);
    CHECK(timeoutMs != 0 && timeoutMs <= LONGEST_WAIT_MS);
    g_waitFault = CALL_FAULT_NONE;
    if (fault == CALL_FAULT_UNANSWERED) {
        return 0;
    }
    if (fault == CALL_FAULT_WAIT) {
        g_lateCall = *context;
    }
    if (fault == CALL_FAULT_WAIT || g_machine.Driver != MachineDisplayDriverRuns) {
        errno = ETIMEDOUT;
        return -1;
    }
    for (unsigned i = 0;
         i < LOOP_TURNS && gracht_client_get_status(client, context) == GRACHT_MESSAGE_INPROGRESS; i++) {
        DisplayMesaPumpServer(1);
        __RunMessageLoop();
    }
    CHECK(gracht_client_get_status(client, context) == GRACHT_MESSAGE_COMPLETED);
    return 0;
}

/** Tells whether a call comes from the display session, and not from Mesa or from a case. */
static bool
__IsOfSession(gracht_client_t* client)
{
    return client == g_runtime.Client && !g_caseCalls;
}

/**
 * Tells whether the send of a call must fail, and keeps a fault of its wait. The kernel finds no
 * receiver for a message to a driver that is gone.
 */
static bool
__SendFails(gracht_client_t* client, const char* call)
{
    if (!__IsOfSession(client)) {
        return false;
    }
    if (g_inHandler) {
        __Fail("an event handler calls the display");
    }
    if (g_machine.Driver == MachineDisplayDriverGone) {
        errno = ECONNRESET;
        return true;
    }
    if (g_faultyCall == NULL || strcmp(g_faultyCall, call) != 0) {
        return false;
    }
    g_waitFault = g_callFault == CALL_FAULT_WAIT || g_callFault == CALL_FAULT_UNANSWERED ? g_callFault :
        CALL_FAULT_NONE;
    errno = ECONNRESET;
    return g_callFault == CALL_FAULT_SEND;
}

/** Tells whether the answer of a call can not be read. It was taken off the connection then. */
static bool
__ResultFails(gracht_client_t* client, const char* call)
{
    return __IsOfSession(client) && g_faultyCall != NULL && strcmp(g_faultyCall, call) == 0 &&
        g_callFault == CALL_FAULT_RESULT;
}

int __real_ctt_display_open(gracht_client_t* client, struct gracht_message_context* context, const uuid_t device,
    const uint32_t version, const uint32_t flags);

int
__wrap_ctt_display_open(gracht_client_t* client, struct gracht_message_context* context, const uuid_t device,
    const uint32_t version, const uint32_t flags)
{
    if (__IsOfSession(client)) {
        __Note("open-session");
        CHECK(device == DISPLAY_TEST_DEVICE_ID && flags == 0);
        CHECK(((struct vali_link_message*)context)->address.Data.GlobalHandleID == DISPLAY_DRIVER);
        if (g_beforeSession != NULL) {
            g_beforeSession();
        }
    }
    return __SendFails(client, "open") ? -1 : __real_ctt_display_open(client, context, device, version, flags);
}

int __real_ctt_display_open_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* status,
    struct ctt_displaysessionref* session, struct sys_grant_token* token);

int
__wrap_ctt_display_open_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* status,
    struct ctt_displaysessionref* session, struct sys_grant_token* token)
{
    int result = __real_ctt_display_open_result(client, context, status, session, token);

    if (__ResultFails(client, "open")) {
        memset(token, 0xA5, sizeof(*token));
        return -1;
    }
    return result;
}

int __real_ctt_display_get_output(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session, const uint32_t index);

int
__wrap_ctt_display_get_output(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session, const uint32_t index)
{
    return __SendFails(client, "get_output") ? -1 : __real_ctt_display_get_output(client, context, session, index);
}

int __real_ctt_display_get_output_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* status, struct ctt_displayoutputinfo* info);

int
__wrap_ctt_display_get_output_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* status, struct ctt_displayoutputinfo* info)
{
    int result = __real_ctt_display_get_output_result(client, context, status, info);

    return __ResultFails(client, "get_output") ? -1 : result;
}

int __real_ctt_display_get_mode(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session, const uint32_t output, const uint32_t index);

int
__wrap_ctt_display_get_mode(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session, const uint32_t output, const uint32_t index)
{
    return __SendFails(client, "get_mode") ? -1 :
        __real_ctt_display_get_mode(client, context, session, output, index);
}

int __real_ctt_display_get_mode_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* status, struct ctt_displaymode* mode);

int
__wrap_ctt_display_get_mode_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* status, struct ctt_displaymode* mode)
{
    int result = __real_ctt_display_get_mode_result(client, context, status, mode);

    return __ResultFails(client, "get_mode") ? -1 : result;
}

int __real_ctt_display_close(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session);

int
__wrap_ctt_display_close(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session)
{
    if (__IsOfSession(client)) {
        __Note("close-session");
    }
    return __SendFails(client, "close") ? -1 : __real_ctt_display_close(client, context, session);
}

int __real_ctt_display_close_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* status);

int
__wrap_ctt_display_close_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* status)
{
    int result = __real_ctt_display_close_result(client, context, status);

    return __ResultFails(client, "close") ? -1 : result;
}

int __real_ctt_display_subscribe(gracht_client_t* client, struct gracht_message_context* context);

int
__wrap_ctt_display_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    return __SendFails(client, "subscribe") ? -1 : __real_ctt_display_subscribe(client, context);
}

int __real_ctt_display_unsubscribe(gracht_client_t* client, struct gracht_message_context* context);

int
__wrap_ctt_display_unsubscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    return __SendFails(client, "unsubscribe") ? -1 : __real_ctt_display_unsubscribe(client, context);
}

// ---------------------------------------------------------------------------------------------
// The device manager and the waits of usched

oserr_t
OSServiceWaitForDevice(size_t timeout)
{
    CHECK(timeout != 0 && timeout <= LONGEST_WAIT_MS);
    return g_deviceManagerStatus;
}

uuid_t
OSServiceGetDevice(void)
{
    return DEVICE_MANAGER;
}

int
sys_device_client_register(gracht_client_t* client, const struct sys_device_client_events* events)
{
    CHECK(client == g_runtime.Client && g_deviceEvents == NULL);
    g_deviceEvents = events;
    return 0;
}

void
sys_device_client_unregister(gracht_client_t* client)
{
    CHECK(client == g_runtime.Client && g_deviceEvents != NULL);
    g_deviceEvents = NULL;
}

int
sys_device_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    CHECK(client == g_runtime.Client);
    CHECK(((struct vali_link_message*)context)->address.Data.GlobalHandleID == DEVICE_MANAGER);
    if (g_deviceSubscribeFails) {
        return -1;
    }
    g_deviceManager = DEVICE_MANAGER_SUBSCRIBED;
    return 0;
}

int
sys_device_unsubscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    CHECK(client == g_runtime.Client);
    CHECK(((struct vali_link_message*)context)->address.Data.GlobalHandleID == DEVICE_MANAGER);
    g_deviceManager = DEVICE_MANAGER_UNKNOWN_CLIENT;
    return 0;
}

int
sys_device_get_devices_by_protocol(gracht_client_t* client, struct gracht_message_context* context,
    const uint16_t protocol)
{
    (void)context;
    CHECK(client == g_runtime.Client && protocol == SERVICE_CTT_DISPLAY_ID);
    if (g_deviceAskFails) {
        return -1;
    }

    // the device manager sends nothing to a client that it does not know
    if (g_deviceManager == DEVICE_MANAGER_SUBSCRIBED) {
        g_deviceManager = DEVICE_MANAGER_ASKED;
    }
    return 0;
}

static void
__SendDevice(uuid_t device, uuid_t driver, uint16_t protocol)
{
    g_inHandler = true;
    g_deviceEvents->protocol_device(g_runtime.Client, NULL, device, driver, protocol);
    g_inHandler = false;
}

void
screen_mtx_lock(struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(!g_searchLockHeld);
    g_searchLockHeld = true;
}

void
screen_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(g_searchLockHeld);
    g_searchLockHeld = false;
}

void
screen_cnd_notify_all(struct usched_cnd* condition)
{
    (void)condition;
    CHECK(g_searchLockHeld);
}

int
screen_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    CHECK(microseconds != 0 && microseconds <= LONGEST_WAIT_MS * 1000U);
    g_searchLimit = (struct timespec) { 77, 0 };
    *until = g_searchLimit;
    return 0;
}

/**
 * The wait for the display driver. The message loop runs in it and hands over what the device
 * manager has sent: a driver whose protocol differs only in the high byte, and the display driver.
 */
int
screen_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    if (g_inHandler) {
        __Fail("an event handler waits");
    }
    CHECK(g_searchLockHeld && until != NULL && until->tv_sec == g_searchLimit.tv_sec);
    (void)condition;
    if (g_deviceManager != DEVICE_MANAGER_ASKED || g_deviceEvents == NULL) {
        errno = ETIME;
        return -1;
    }
    g_deviceManager = DEVICE_MANAGER_SUBSCRIBED;
    screen_mtx_unlock(mutex);
    __SendDevice(DISPLAY_TEST_DEVICE_ID + 1U, OTHER_DRIVER, SERVICE_CTT_DISPLAY_ID ^ 0x100U);
    if (!g_noDisplayDriver) {
        __SendDevice(DISPLAY_TEST_DEVICE_ID, DISPLAY_DRIVER, SERVICE_CTT_DISPLAY_ID);
        __SendDevice(DISPLAY_TEST_DEVICE_ID + 1U, OTHER_DRIVER, SERVICE_CTT_DISPLAY_ID);
    }
    screen_mtx_lock(mutex);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// What the cases have in common

#define START_CALLS "display initialize api config context window width height current renderer open-session register"
#define END_CALLS   "unregister destroy-renderer release destroy-window destroy-context terminate close-session"

static const unsigned int g_output = 0;

/** A machine with a graphics driver, as the Raspberry Pi. A small mode makes the pictures fast. */
static void
__StartMachine(void)
{
    MachineStart("vioarr-screen");
    MachineChangeMode(MODE_WIDTH, MODE_HEIGHT, MODE_RATE);
    DisplayTestConnect(&g_machine.Fixture, &g_runtime);
}

/** The sessions of the service that are open, on the runtime's connection or on another one. */
static unsigned
__CountSessions(bool ofRuntime)
{
    const struct DisplayService* service = g_machine.Fixture.Service;
    unsigned                     count = 0;

    for (unsigned i = 0; i < service->Info.MaxSessions; i++) {
        const struct DisplaySessionSlot* session = &service->Sessions[i];
        if (session->State == DisplaySessionStateOpen &&
            (session->Caller.Endpoint == (uint64_t)g_runtime.Endpoint) == ofRuntime) {
            CHECK(!ofRuntime || session->Access == DisplaySessionReadOnly);
            count++;
        }
    }
    return count;
}

/** Ends the machine. The kernel has told the service about every handle that was released. */
static void
__StopMachine(void)
{
    unsigned ended = 0;
    uuid_t   resource;

    CHECK(g_deviceEvents == NULL && g_deviceManager == DEVICE_MANAGER_UNKNOWN_CLIENT);
    CHECK(!g_searchLockHeld);
    MachineSetDriver(MachineDisplayDriverRuns);
    if (g_displayMesa.Fixture != NULL) {
        // the connection of Mesa was opened, so calls can be left whose answer nobody waited for
        DisplayMesaPumpServer(0);
    }
    while (DisplayTestNextReported(&g_machine.Fixture.Handles, &resource)) {
        ended += DisplayServiceSessionHandleClosed(g_machine.Fixture.Service, resource) == OS_EOK;
    }
    if (__CountSessions(true) != 0) {
        __Fail("the display session was not closed");
    }
    if (ended != g_endedByHandle) {
        __Fail("%u sessions ended by their handle, expected %u", ended, g_endedByHandle);
    }
    g_endedByHandle = 0;
    DisplayTestDisconnect(&g_machine.Fixture, &g_runtime);
    MachineStop();
}

/** A machine without one, whose display shows copies. Mesa draws with the CPU there. */
static void
__StartSoftwareMachine(void)
{
    MachineStartCopying("vioarr-screen");
    MachineChangeMode(MODE_WIDTH, MODE_HEIGHT, MODE_RATE);
    DisplayTestConnect(&g_machine.Fixture, &g_runtime);
    g_machine.Graphics = OS_ENOENT;
    g_machine.Software = MachineSoftwareBuilt;
}

static vioarr_screen_t*
__CreateScreen(void)
{
    video_output_t   output = g_output;
    vioarr_screen_t* screen = vioarr_screen_create(&output);

    if (screen == NULL) {
        __Fail("the screen was not created");
    }
    return screen;
}

static void
__CreateFails(void)
{
    video_output_t output = g_output;

    CHECK(vioarr_screen_create(&output) == NULL);
}

static void
__ShowFrames(vioarr_screen_t* screen, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        CHECK(DriFrontendDraw() != NULL);
        CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_OK);
    }
    CHECK(vioarr_screen_valid(screen));
    CHECK(g_machine.WrongDraws == 0 && g_machine.ClientWaits == 0);
}

static void
__DestroyScreen(vioarr_screen_t* screen)
{
    vioarr_screen_destroy(screen);
    CHECK(eglGetCurrentContext() == EGL_NO_CONTEXT);
    CHECK(g_machine.Client == NULL);
}

// ---------------------------------------------------------------------------------------------
// The cases

static void
__RunWholeLife(void)
{
    vioarr_screen_t* screen = __CreateScreen();
    EGLint           version = 0;
    int              width = 0;
    int              height = 0;

    EXPECT_CALLS(START_CALLS);
    CHECK(g_machine.FirstPictureBlack == 1);
    CHECK(__CountInLog("100 x 20 at 59940 mHz, drawn by the stand-in") == 1);
    CHECK(__CountSessions(true) == 1 && __CountSessions(false) == 1);
    CHECK(eglQueryContext(eglGetCurrentDisplay(), eglGetCurrentContext(), EGL_CONTEXT_CLIENT_VERSION, &version));
    CHECK(version == 3);

    CHECK(vioarr_region_x(vioarr_screen_region(screen)) == 0 && vioarr_region_y(vioarr_screen_region(screen)) == 0);
    CHECK(vioarr_region_width(vioarr_screen_region(screen)) == (int)MODE_WIDTH);
    CHECK(vioarr_region_height(vioarr_screen_region(screen)) == (int)MODE_HEIGHT);
    vioarr_screen_framebuffer_size(screen, &width, &height);
    CHECK(width == (int)MODE_WIDTH && height == (int)MODE_HEIGHT);
    CHECK(vioarr_screen_refresh_rate(screen) == MODE_RATE);
    CHECK(vioarr_screen_publish_modes(screen, CLIENT) == 0 && g_modeEvents == 1);
    CHECK_MODE(0, CURRENT | PREFERRED, (int)MODE_WIDTH, (int)MODE_HEIGHT, 59);
    CHECK(vioarr_screen_publish_modes(NULL, CLIENT) == -1);
    g_calls[0] = '\0';

    __ShowFrames(screen, 1);
    EXPECT_CALLS("swap");
    __ShowFrames(screen, 20);
    g_calls[0] = '\0';
    CHECK(__CountInLog("failed") == 0);

    __DestroyScreen(screen);
    EXPECT_CALLS(END_CALLS);
    CHECK(__CountInLog("failed") == 0);
}

static void
__TestLife(void)
{
    __StartMachine();
    __RunWholeLife();
    CHECK(g_machine.Presents == 21);
    __StopMachine();
}

static void
__TestSoftwareLife(void)
{
    __StartSoftwareMachine();
    __RunWholeLife();
    __StopMachine();
}

static void
__TestPace(void)
{
    vioarr_screen_t* screen;
    uint64_t         refreshes;

    // each show waits for the frame before it, which takes one refresh
    __StartMachine();
    screen = __CreateScreen();
    __ShowFrames(screen, 3);
    refreshes = g_machine.Refreshes;
    __ShowFrames(screen, 30);
    CHECK(g_machine.Refreshes == refreshes + 30U);
    __DestroyScreen(screen);
    __StopMachine();
}

static void
__TestSecondLife(void)
{
    // the second end, and a start with new objects after the first one
    __StartMachine();
    vioarr_screen_destroy(NULL);
    EXPECT_CALLS("");
    for (int i = 0; i < 2; i++) {
        vioarr_screen_t* screen = __CreateScreen();
        EXPECT_CALLS(START_CALLS);
        __ShowFrames(screen, 2);
        g_calls[0] = '\0';
        __DestroyScreen(screen);
        EXPECT_CALLS(END_CALLS);
    }
    __StopMachine();
}

/**
 * Each step of the start that EGL can refuse. What was made before it is released, and nothing
 * else is.
 */
static void
__TestStartFails(void)
{
    static const struct {
        const char* Call;
        const char* Calls;
        const char* Log;
    } steps[] = {
        { "display", "display", "eglGetDisplay failed" },
        { "initialize", "display initialize", "eglInitialize failed on try 1" },
        { "api", "display initialize api release terminate", "eglBindAPI failed" },
        { "config", "display initialize api config release terminate", "eglChooseConfig failed" },
        { "context", "display initialize api config context release terminate", "eglCreateContext failed" },
        { "window", "display initialize api config context window release destroy-context terminate",
          "eglCreateWindowSurface failed" },
        { "width", "display initialize api config context window width release destroy-window destroy-context "
          "terminate", "the window has no size" },
        { "current", "display initialize api config context window width height current release destroy-window "
          "destroy-context terminate", "eglMakeCurrent failed" }
    };

    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        g_log[0] = '\0';
        g_fault  = (struct Fault) { .Call = steps[i].Call, .Error = EGL_BAD_ALLOC, .Times = 1 };
        __StartMachine();
        __CreateFails();
        EXPECT_CALLS(steps[i].Calls);
        if (__CountInLog(steps[i].Log) != 1 || __CountInLog("0x3003") != 1) {
            __Fail("the log of the step %s is wrong", steps[i].Call);
        }
        CHECK(g_machine.Client == NULL);
        __StopMachine();
    }
}

static void
__TestPartsFail(void)
{
    // the failures that are no failure of EGL
    g_noConfig = true;
    __StartMachine();
    __CreateFails();
    EXPECT_CALLS("display initialize api config release terminate");
    CHECK(__CountInLog("no configuration for a window with OpenGL ES 3.0") == 1);
    g_noConfig = false;

    g_windowHeight = 0;
    __CreateFails();
    EXPECT_CALLS("display initialize api config context window width height release destroy-window destroy-context "
                 "terminate");
    CHECK(__CountInLog("the window has no size") == 1);
    g_windowHeight = -1;

    g_rendererFails = true;
    __CreateFails();
    EXPECT_CALLS("display initialize api config context window width height current renderer release destroy-window "
                 "destroy-context terminate");
    CHECK(__CountInLog("failed to create the renderer") == 1);
    g_rendererFails = false;

    g_objectFails = true;
    __CreateFails();
    EXPECT_CALLS(START_CALLS " destroy-renderer release destroy-window destroy-context terminate close-session");
    CHECK(__CountInLog("failed to register the screen") == 1);
    g_objectFails = false;

    __DestroyScreen(__CreateScreen());
    __StopMachine();
}

static void
__TestNoDriver(void)
{
    __StartMachine();
    g_machine.Graphics = OS_ENOENT;
    __CreateFails();
    EXPECT_CALLS("display initialize initialize initialize initialize initialize initialize initialize initialize");
    CHECK(__CountInLog("eglInitialize failed on try 8, egl error 0x3001") == 1);
    __StopMachine();
}

static void
__TestLateDriver(void)
{
    vioarr_screen_t* screen;

    __StartMachine();
    g_machine.Graphics = OS_ENOENT;
    g_lateDriver       = 3;
    screen = __CreateScreen();
    CHECK(__CountInLog("eglInitialize failed") == 2);
    __ShowFrames(screen, 2);
    __DestroyScreen(screen);
    __StopMachine();
}

static void
__TestOtherOutput(void)
{
    video_output_t output = 1;

    // the platform has one output, and must be the one to refuse another
    __StartMachine();
    CHECK(vioarr_screen_create(&output) == NULL);
    CHECK(__CountInLog("eglCreateWindowSurface failed, egl error 0x300b") == 1);
    __StopMachine();
}

static void
__TestFailedShow(void)
{
    vioarr_screen_t* screen;

    // the display refuses one frame, as the graphics service never got its job
    __StartMachine();
    screen = __CreateScreen();
    __ShowFrames(screen, 3);
    CHECK(DriFrontendDraw() != NULL);
    g_driFrontendFault = DriFrontendFaultSubmitLost;
    CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_FAILED);
    CHECK(vioarr_screen_valid(screen));
    CHECK(__CountInLog("eglSwapBuffers failed, egl error 0x300d") == 1);
    __ShowFrames(screen, 3);
    __DestroyScreen(screen);
    __StopMachine();
}

static void
__TestFailureLog(void)
{
    vioarr_screen_t* screen;

    __StartMachine();
    screen  = __CreateScreen();
    g_fault = (struct Fault) { .Call = "swap", .Error = EGL_BAD_SURFACE, .Times = 3 };
    for (int i = 0; i < 3; i++) {
        CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_FAILED);
    }
    CHECK(__CountInLog("eglSwapBuffers failed, egl error 0x300d") == 1);

    // another reason is logged, and the first one again after a frame that was shown
    g_fault = (struct Fault) { .Call = "swap", .Error = EGL_BAD_ALLOC, .Times = 1 };
    CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_FAILED);
    CHECK(__CountInLog("eglSwapBuffers failed, egl error 0x3003") == 1);
    __ShowFrames(screen, 1);
    g_fault = (struct Fault) { .Call = "swap", .Error = EGL_BAD_ALLOC, .Times = 1 };
    CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_FAILED);
    CHECK(__CountInLog("eglSwapBuffers failed, egl error 0x3003") == 2);
    __ShowFrames(screen, 1);
    __DestroyScreen(screen);
    __StopMachine();
}

static void
__TestLostWindow(void)
{
    vioarr_screen_t* screen;
    unsigned         swaps;

    // the display driver ends, and no call reaches it any more
    __StartMachine();
    screen = __CreateScreen();
    __ShowFrames(screen, 3);
    MachineRefresh(2);
    CHECK(DriFrontendDraw() != NULL);
    MachineSetDriver(MachineDisplayDriverGone);
    CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_LOST);
    CHECK(!vioarr_screen_valid(screen));
    CHECK(__CountInLog("eglSwapBuffers failed, egl error 0x300b") == 1);

    swaps = g_swaps;
    CHECK(vioarr_screen_show(screen) == VIOARR_SHOW_LOST);
    CHECK(g_swaps == swaps);
    g_calls[0] = '\0';
    vioarr_screen_destroy(screen);
    EXPECT_CALLS(END_CALLS);
    CHECK(eglGetCurrentContext() == EGL_NO_CONTEXT);

    // no close reached the driver, neither the one of Mesa nor the one of the screen
    g_endedByHandle = 2;
    __StopMachine();

    // a new driver has a new service, and a new screen works on it
    __StartMachine();
    screen = __CreateScreen();
    CHECK(vioarr_screen_valid(screen));
    __ShowFrames(screen, 3);
    __DestroyScreen(screen);
    __StopMachine();
}

static void
__TestEndFails(void)
{
    static const struct {
        const char* Call;
        const char* Log;
    } steps[] = {
        { "release", "eglMakeCurrent without a context failed" },
        { "destroy-window", "eglDestroySurface failed" },
        { "destroy-context", "eglDestroyContext failed" },
        { "terminate", "eglTerminate failed" }
    };

    // the rest is released all the same
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        vioarr_screen_t* screen;

        g_log[0] = '\0';
        __StartMachine();
        screen = __CreateScreen();
        __ShowFrames(screen, 1);
        g_calls[0] = '\0';
        g_fault = (struct Fault) { .Call = steps[i].Call, .Error = EGL_BAD_ACCESS, .Times = 1, .Runs = true };
        vioarr_screen_destroy(screen);
        EXPECT_CALLS(END_CALLS);
        if (__CountInLog(steps[i].Log) != 1 || __CountInLog("0x3002") != 1) {
            __Fail("the log of the step %s is wrong", steps[i].Call);
        }
        __StopMachine();
    }
}

static void
__TestUnknownRenderer(void)
{
    // GL gives no name after an error
    g_noRendererName = true;
    __StartMachine();
    __DestroyScreen(__CreateScreen());
    CHECK(__CountInLog("drawn by an unknown renderer") == 1);
    __StopMachine();
}

/** Gives the output a list of two modes. */
static void
__SetModes(struct DisplayMode first, struct DisplayMode second)
{
    g_machine.Fixture.Backend.Modes[0][0] = first;
    g_machine.Fixture.Backend.Modes[0][1] = second;
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 2;
    g_machine.Fixture.Backend.Outputs[0].ListNumber++;
}

/** Creates a screen for a list of two modes and checks its rate. The warnings are counted. */
static vioarr_screen_t*
__CreateWithModes(struct DisplayMode first, struct DisplayMode second, unsigned rate, unsigned warnings)
{
    vioarr_screen_t* screen;

    g_log[0]     = '\0';
    g_modeEvents = 0;
    __StartMachine();
    __SetModes(first, second);
    screen = __CreateScreen();

    // a case can have changed the list, and the clock of the machine goes by its rate
    __SetModes(first, second);
    if (vioarr_screen_refresh_rate(screen) != rate) {
        __Fail("the rate is %u, expected %u", vioarr_screen_refresh_rate(screen), rate);
    }
    CHECK(__CountInLog("tells no refresh rate") == warnings);
    CHECK(vioarr_screen_publish_modes(screen, CLIENT) == 0);
    return screen;
}

static void
__EndWithModes(vioarr_screen_t* screen)
{
    __DestroyScreen(screen);
    __StopMachine();
}

static void
__TestModes(void)
{
    vioarr_screen_t* screen;

    // two modes of the size, and the monitor prefers the second one
    screen = __CreateWithModes((struct DisplayMode) { 100, 20, 60000, 0 },
        (struct DisplayMode) { 100, 20, 30000, DISPLAY_MODE_PREFERRED }, 30000U, 0);
    CHECK(g_modeEvents == 2);
    CHECK_MODE(0, 0, 100, 20, 60);
    CHECK_MODE(1, CURRENT | PREFERRED, 100, 20, 30);
    __EndWithModes(screen);

    // it prefers none, so the window has the first one
    screen = __CreateWithModes((struct DisplayMode) { 100, 20, 50000, 0 },
        (struct DisplayMode) { 100, 20, 30000, 0 }, 50000U, 0);
    CHECK_MODE(0, CURRENT, 100, 20, 50);
    CHECK_MODE(1, 0, 100, 20, 30);
    __EndWithModes(screen);

    // the window has the preferred mode, which is not the first one, and another size comes first
    screen = __CreateWithModes((struct DisplayMode) { 64, 32, 75000, 0 },
        (struct DisplayMode) { 100, 20, 30000, DISPLAY_MODE_PREFERRED }, 30000U, 0);
    CHECK_MODE(0, 0, 64, 32, 75);
    CHECK_MODE(1, CURRENT | PREFERRED, 100, 20, 30);
    __EndWithModes(screen);
}

static void
__TakeModeOfTheHeight(void)
{
    __SetModes((struct DisplayMode) { 64, 20, 75000, 0 }, (struct DisplayMode) { 100, 20, 30000, 0 });
}

static void
__TakeModeOfTheWidth(void)
{
    __SetModes((struct DisplayMode) { 100, 32, 50000, 0 }, (struct DisplayMode) { 100, 20, 30000, 0 });
}

/**
 * The first mode has only the width or the height of the window. The monitor prefers none, so the
 * list changes after the window was made, or the window would have the first one.
 */
static void
__TestModesOfOneSide(void)
{
    static const struct DisplayMode mode = { 100, 20, 60000, DISPLAY_MODE_PREFERRED };
    static const struct DisplayMode other = { 64, 32, 60000, 0 };

    g_beforeSession = __TakeModeOfTheHeight;
    __EndWithModes(__CreateWithModes(mode, other, 30000U, 0));
    g_beforeSession = __TakeModeOfTheWidth;
    __EndWithModes(__CreateWithModes(mode, other, 30000U, 0));
}

static void
__TakeRateOfZero(void)
{
    __SetModes((struct DisplayMode) { 100, 20, 0, DISPLAY_MODE_PREFERRED },
        (struct DisplayMode) { 100, 20, 30000, 0 });
}

static void
__TestRateOfZero(void)
{
    vioarr_screen_t* screen;

    // Mesa makes no window for a rate of 0, so the list changes after that. The engine divides by
    // the rate.
    g_beforeSession = __TakeRateOfZero;
    screen = __CreateWithModes((struct DisplayMode) { 100, 20, 50000, DISPLAY_MODE_PREFERRED },
        (struct DisplayMode) { 100, 20, 30000, 0 }, 60000U, 1);
    CHECK_MODE(0, CURRENT | PREFERRED, 100, 20, 60);
    CHECK_MODE(1, 0, 100, 20, 30);
    __EndWithModes(screen);
}

static void
__TakeOtherMonitor(void)
{
    __SetModes((struct DisplayMode) { 64, 32, 75000, DISPLAY_MODE_PREFERRED },
        (struct DisplayMode) { 32, 32, 75000, 0 });
}

static void
__TestNoModeOfTheSize(void)
{
    vioarr_screen_t* screen;

    // another monitor came after the window was made, and the window keeps its size
    g_beforeSession = __TakeOtherMonitor;
    screen = __CreateWithModes((struct DisplayMode) { 100, 20, 30000, DISPLAY_MODE_PREFERRED },
        (struct DisplayMode) { 64, 32, 30000, 0 }, 60000U, 1);
    CHECK(g_modeEvents == 1);
    CHECK_MODE(0, CURRENT | PREFERRED, 100, 20, 60);
    __ShowFrames(screen, 2);
    __EndWithModes(screen);
}

/**
 * Creates a screen whose display session can not be used, and checks that it works all the same,
 * with one warning.
 */
static void
__WorksWithoutSession(const char* warning)
{
    vioarr_screen_t* screen = __CreateScreen();

    if (__CountInLog("[vioarr_display]") != 1 || __CountInLog(warning) != 1) {
        __Fail("there must be one warning, with \"%s\"", warning);
    }
    CHECK(vioarr_screen_refresh_rate(screen) == 60000U);
    CHECK(__CountInLog("tells no refresh rate") == 0);
    g_modeEvents = 0;
    CHECK(vioarr_screen_publish_modes(screen, CLIENT) == 0 && g_modeEvents == 1);
    CHECK_MODE(0, CURRENT | PREFERRED, 100, 20, 60);
    __ShowFrames(screen, 3);
    __DestroyScreen(screen);
}

/** Opens a session on the connection of the runtime, as another part of the server would. */
static struct ctt_displaysessionref
__OpenAsCase(uint32_t version)
{
    struct ctt_displaysessionref session;

    g_caseCalls = true;
    CHECK(DisplayTestOpen(&g_machine.Fixture, &g_runtime, version, 0U, &session) == OS_EOK);
    g_caseCalls = false;
    return session;
}

static void
__CloseAsCase(struct ctt_displaysessionref session)
{
    g_caseCalls = true;
    CHECK(DisplayTestClose(&g_machine.Fixture, &g_runtime, &session) == OS_EOK);
    g_caseCalls = false;
}

/**
 * The answer of a call arrives after its time limit. The message of the call was on the stack of a
 * function that has returned, so the connection must have forgotten the call by then. Otherwise it
 * keeps the answer for a caller that never comes.
 */
static void
__TestLateAnswer(void)
{
    static const char* const calls[] = { "open", "get_output", "get_mode" };

    for (size_t i = 0; i < 3; i++) {
        vioarr_screen_t* screen;

        __StartMachine();
        g_faultyCall = calls[i];
        g_callFault  = CALL_FAULT_WAIT;
        screen       = __CreateScreen();
        g_faultyCall = NULL;

        // After the other two calls the session is closed, and the late answer came during that
        // call.
        if (i == 0) {
            DisplayMesaPumpServer(1);
            CHECK(gracht_client_wait_message(g_runtime.Client, NULL, 0) == -1 && errno == ENOENT);
        }
        CHECK(gracht_client_get_status(g_runtime.Client, &g_lateCall) == GRACHT_MESSAGE_ERROR && errno == ENOENT);

        __DestroyScreen(screen);
        if (i == 0) {
            __CloseAsCase(__OpenAsCase(1U));
        }
        __StopMachine();
    }
}

static void
__TestSessionCallsFail(void)
{
    static const char* const calls[] = { "open", "get_output", "get_mode" };
    static const struct {
        enum CallFault Fault;
        const char*    Warning;
    } faults[] = {
        { CALL_FAULT_SEND, "sending %s failed" },
        { CALL_FAULT_WAIT, "%s got no answer" },
        { CALL_FAULT_UNANSWERED, "%s got no answer" },
        { CALL_FAULT_RESULT, "the answer of %s can not be read" }
    };

    for (size_t i = 0; i < 3; i++) {
        for (size_t j = 0; j < 4; j++) {
            char warning[80];

            snprintf(warning, sizeof(warning), faults[j].Warning, calls[i]);
            g_log[0]     = '\0';
            g_calls[0]   = '\0';
            g_faultyCall = calls[i];
            g_callFault  = faults[j].Fault;
            __StartMachine();
            __WorksWithoutSession(warning);
            g_faultyCall = NULL;

            // The service opened a session whose answer was lost. Only its client can close it.
            if (i == 0 && j != 0) {
                __CloseAsCase(__OpenAsCase(1U));
            }
            __StopMachine();
        }
    }
}

static void
__FailImport(void)
{
    g_displayOsHost.FailImport = OS_EPERMISSIONS;
}

static void
__RemoveModes(void)
{
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 0;
}

static void
__TestSessionRefused(void)
{
    struct ctt_displaysessionref session;

    // the connection has another kind of session already, so the service refuses a second one
    __StartMachine();
    session = __OpenAsCase(2U);
    __WorksWithoutSession("open was refused");
    __CloseAsCase(session);
    __StopMachine();

    // the client can not take the handle, so the session is closed again
    g_log[0]        = '\0';
    g_calls[0]      = '\0';
    g_beforeSession = NULL;
    __StartMachine();
    g_beforeSession = __FailImport;
    __WorksWithoutSession("the handle of the session was refused");
    CHECK(strstr(g_calls, "open-session close-session register") != NULL);
    g_beforeSession = NULL;
    __StopMachine();

    // an output without modes
    g_log[0] = '\0';
    __StartMachine();
    g_beforeSession = __RemoveModes;
    __WorksWithoutSession("the output has no modes");
    g_beforeSession = NULL;
    __StopMachine();
}

static void
__TestSearchFails(void)
{
    __StartMachine();
    g_deviceManagerStatus = OS_ETIMEOUT;
    __WorksWithoutSession("the device manager was not found");
    g_deviceManagerStatus = OS_EOK;

    g_log[0]               = '\0';
    g_deviceSubscribeFails = true;
    __WorksWithoutSession("subscribing to the device manager failed");
    g_deviceSubscribeFails = false;

    g_log[0]         = '\0';
    g_deviceAskFails = true;
    __WorksWithoutSession("asking for the display driver failed");
    g_deviceAskFails = false;

    // only the driver of another protocol is there
    g_log[0]          = '\0';
    g_noDisplayDriver = true;
    __WorksWithoutSession("no display driver was found");
    g_noDisplayDriver = false;

    g_log[0]     = '\0';
    g_faultyCall = "subscribe";
    g_callFault  = CALL_FAULT_SEND;
    __WorksWithoutSession("subscribing to the display failed");
    g_faultyCall = NULL;
    __StopMachine();
}

static void
__TestOutputChanged(void)
{
    vioarr_screen_t* screen;

    __StartMachine();
    screen = __CreateScreen();
    __ShowFrames(screen, 2);
    CHECK(DisplayServiceOutputChanged(g_machine.Fixture.Service, 0, DisplayOutputDisconnected) == OS_EOK);
    __RunMessageLoop();
    CHECK(__CountInLog("output 0 changed, its state is 2") == 1);
    __ShowFrames(screen, 2);

    // an event that was still on its way at the end has no receiver
    __DestroyScreen(screen);
    CHECK(ctt_display_event_output_changed_single(g_machine.Fixture.Server, g_runtime.Endpoint, 0,
        CTT_DISPLAYOUTPUTSTATE_CONNECTED) == 0);
    __RunMessageLoop();
    CHECK(__CountInLog("changed, its state") == 1);
    __StopMachine();
}

/**
 * The close of the session fails in every way. The release of its handle ends the session then,
 * as the kernel reports the handle to the service.
 */
static void
__TestCloseFails(void)
{
    static const struct {
        enum CallFault Fault;
        const char*    Log;
        unsigned       EndedByHandle;
    } faults[] = {
        { CALL_FAULT_SEND, "sending close failed", 1 },
        { CALL_FAULT_WAIT, "close got no answer", 0 },
        { CALL_FAULT_UNANSWERED, "close got no answer", 0 },
        { CALL_FAULT_RESULT, "the answer of close can not be read", 0 }
    };

    for (size_t i = 0; i < 4; i++) {
        vioarr_screen_t* screen;

        g_log[0] = '\0';
        __StartMachine();
        screen = __CreateScreen();
        __ShowFrames(screen, 1);
        g_faultyCall     = "close";
        g_callFault      = faults[i].Fault;
        g_endedByHandle  = faults[i].EndedByHandle;
        g_calls[0]       = '\0';
        __DestroyScreen(screen);
        g_faultyCall = NULL;
        EXPECT_CALLS(END_CALLS);
        CHECK(__CountInLog(faults[i].Log) == 1);
        __StopMachine();
    }
}

static const struct TestCase {
    const char* Name;
    void        (*Run)(void);
} g_cases[] = {
    { "life", __TestLife },
    { "software-life", __TestSoftwareLife },
    { "pace", __TestPace },
    { "second-life", __TestSecondLife },
    { "start-fails", __TestStartFails },
    { "parts-fail", __TestPartsFail },
    { "no-driver", __TestNoDriver },
    { "late-driver", __TestLateDriver },
    { "other-output", __TestOtherOutput },
    { "failed-show", __TestFailedShow },
    { "failure-log", __TestFailureLog },
    { "lost-window", __TestLostWindow },
    { "end-fails", __TestEndFails },
    { "unknown-renderer", __TestUnknownRenderer },
    { "modes", __TestModes },
    { "modes-of-one-side", __TestModesOfOneSide },
    { "rate-of-zero", __TestRateOfZero },
    { "no-mode-of-the-size", __TestNoModeOfTheSize },
    { "session-calls-fail", __TestSessionCallsFail },
    { "late-answer", __TestLateAnswer },
    { "session-refused", __TestSessionRefused },
    { "search-fails", __TestSearchFails },
    { "output-changed", __TestOutputChanged },
    { "close-fails", __TestCloseFails }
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
