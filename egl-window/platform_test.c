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
 * EGL platform test
 * - Mesa's EGL with the platform vali, called through the EGL API, on the
 *   real display client and the real display-common. The DRI frontend is a
 *   stand-in (dri_frontend.h), and machine.h describes the rest.
 * - The start and each of its failures, the window values, the first picture,
 *   the order of the calls in a frame, the pacing on the presented event, the
 *   choice of the next buffer and the limit of four, passed deadlines, frames
 *   the display refuses or drops, failures while a buffer is made, the sync
 *   values, the swap interval, and the end of a window and of the display,
 *   with a new start.
 * - Lost answers of the display, events that are lost or fit no frame, a
 *   display or graphics driver that ends or hangs, drawing without a back
 *   buffer, and eglTerminate in the middle of it all.
 * - The software mode: the start without a graphics driver, frames that the driver
 *   copies into the images of a display that cannot wait on rendering, swaps
 *   without a frame, refused and lost frames, and the end.
 * - The start of the surfaceless platform, as far as the choice of its driver.
 */

#include <assert.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dri_frontend.h"
#include "machine.h"
#include "mesa_interface.h"
#include "private.h"

#define __WINDOW ((EGLNativeWindowType)1)

#define __NSEC_PER_MSEC UINT64_C(1000000)

// The display shows a held frame at the latest 2 seconds after it began to
// wait. A deadline of the platform must leave room for that, and must still
// end soon after.
#define __DEADLINE_MIN_NS (UINT64_C(2100) * __NSEC_PER_MSEC)
#define __DEADLINE_MAX_NS (UINT64_C(4000) * __NSEC_PER_MSEC)

// Errors the display client logged (testing/graphics/v3d_vali_log.c).
extern unsigned int g_v3dValiLogErrors;

/** What an application holds. */
struct __Application {
    EGLDisplay Display;
    EGLConfig  Config;
    EGLContext Context;
    EGLSurface Surface;
};

/////////////////////////////////////////////////////////////////////////////
// Steps the tests share.

static void
__Initialize(
    _Out_ struct __Application* application)
{
    static const EGLint attributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE
    };
    EGLint count = 0;

    memset(application, 0, sizeof(*application));
    application->Display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    assert(application->Display != EGL_NO_DISPLAY);
    assert(eglInitialize(application->Display, NULL, NULL));
    assert(eglBindAPI(EGL_OPENGL_ES_API));
    assert(eglChooseConfig(application->Display, attributes, &application->Config, 1, &count) && count == 1);
}

static void
__CreateContext(
    _InOut_ struct __Application* application)
{
    static const EGLint attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };

    application->Context = eglCreateContext(application->Display, application->Config, EGL_NO_CONTEXT, attributes);
    assert(application->Context != EGL_NO_CONTEXT);
}

static void
__CreateWindow(
    _InOut_ struct __Application* application)
{
    application->Surface = eglCreateWindowSurface(application->Display, application->Config, __WINDOW, NULL);
    assert(application->Surface != EGL_NO_SURFACE);
    assert(eglMakeCurrent(application->Display, application->Surface, application->Surface, application->Context));
}

/** A machine that runs, and an application with a window that is current. */
static void
__Start(
    _Out_ struct __Application* application,
    _In_  const char*           suite)
{
    MachineStart(suite);
    __Initialize(application);
    __CreateContext(application);
    __CreateWindow(application);
}

static void
__DestroyWindow(
    _InOut_ struct __Application* application)
{
    assert(eglMakeCurrent(application->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroySurface(application->Display, application->Surface));
    application->Surface = EGL_NO_SURFACE;
}

/** Ends the application in the plain order. Nothing may be left. */
static void
__End(
    _InOut_ struct __Application* application)
{
    __DestroyWindow(application);
    assert(eglDestroyContext(application->Display, application->Context));
    assert(eglTerminate(application->Display));
    assert(g_machine.WrongDraws == 0 && g_machine.ClientWaits == 0);
    MachineStop();
}

/** EGL logged one line since the counts were read, and the client none. */
static void
__ExpectOneLine(
    _In_ uint32_t warningsBefore,
    _In_ uint32_t errorsBefore)
{
    assert(g_machine.EglWarnings == warningsBefore + 1U);
    assert(g_v3dValiLogErrors == errorsBefore);
}

static void
__Draw(void)
{
    assert(DriFrontendDraw() != NULL);
}

static void
__Swap(
    _In_ const struct __Application* application)
{
    assert(eglSwapBuffers(application->Display, application->Surface));
    assert(eglGetError() == EGL_SUCCESS);
}

static void
__SwapFails(
    _In_ const struct __Application* application,
    _In_ EGLint                      expected)
{
    assert(!eglSwapBuffers(application->Display, application->Surface));
    assert(eglGetError() == expected);
}

/** The storage of the newest frame that the display got. */
static const struct DisplayTestStorage*
__NewestShown(void)
{
    return DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0)->Storage;
}

static uint32_t
__Count(
    _In_ char letter)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < g_machine.TraceLength; i++) {
        count += g_machine.Trace[i] == letter;
    }
    return count;
}

static void
__ExpectTrace(
    _In_ const char* expected)
{
    if (strcmp(g_machine.Trace, expected) != 0) {
        fprintf(stderr, "trace \"%s\", expected \"%s\"\n", g_machine.Trace, expected);
        abort();
    }
}

struct __SyncValues {
    EGLuint64KHR Time;
    EGLuint64KHR Sequence;
    EGLuint64KHR Frames;
};

static struct __SyncValues
__ReadSync(
    _In_ const struct __Application* application)
{
    PFNEGLGETSYNCVALUESCHROMIUMPROC getSyncValues =
        (PFNEGLGETSYNCVALUESCHROMIUMPROC)eglGetProcAddress("eglGetSyncValuesCHROMIUM");
    struct __SyncValues values = { 0 };

    assert(getSyncValues != NULL);
    assert(getSyncValues(application->Display, application->Surface, &values.Time, &values.Sequence, &values.Frames));
    return values;
}

/////////////////////////////////////////////////////////////////////////////
// The start.

/**
 * eglInitialize opens one screen and one control session. Every configuration
 * draws XRGB8888 into a window, without multisampling, with swap interval 1.
 */
static void
__TestInitialize(void)
{
    struct __Application application;
    EGLConfig            configs[32];
    EGLint               count = 0;
    EGLint               value;
    EGLint               i;

    MachineStart("egl-initialize");
    __Initialize(&application);
    assert(g_machine.ScreenCreates == 1 && g_machine.Fixture.Handles.Count == 1);
    assert(strstr(eglQueryString(application.Display, EGL_EXTENSIONS), "EGL_CHROMIUM_sync_control") != NULL);

    assert(eglGetConfigs(application.Display, configs, 32, &count));
    // One without and one with a depth and stencil buffer.
    assert(count == 2);
    for (i = 0; i < count; i++) {
        assert(eglGetConfigAttrib(application.Display, configs[i], EGL_SURFACE_TYPE, &value));
        assert(value == EGL_WINDOW_BIT);
        assert(eglGetConfigAttrib(application.Display, configs[i], EGL_BUFFER_SIZE, &value) && value == 24);
        assert(eglGetConfigAttrib(application.Display, configs[i], EGL_ALPHA_SIZE, &value) && value == 0);
        assert(eglGetConfigAttrib(application.Display, configs[i], EGL_SAMPLES, &value) && value == 0);
        assert(eglGetConfigAttrib(application.Display, configs[i], EGL_MIN_SWAP_INTERVAL, &value) && value == 1);
        assert(eglGetConfigAttrib(application.Display, configs[i], EGL_MAX_SWAP_INTERVAL, &value) && value == 1);
    }

    // The output stays as it was until a window exists.
    assert(DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0) == NULL);
    MachineTraceClear();
    assert(eglTerminate(application.Display));
    // The driver lets go of the images before the display session ends.
    __ExpectTrace("ZX");
    MachineStop();
}

/** An error that EGL reported to the application (EGL_KHR_debug). */
struct __Report {
    EGLenum Error;
    char    Text[128];
};

static struct __Report g_reports[8];
static uint32_t        g_reportCount;

static void EGLAPIENTRY
__OnReport(
    EGLenum     error,
    const char* command,
    EGLint      type,
    EGLLabelKHR thread,
    EGLLabelKHR object,
    const char* message)
{
    (void)command;
    (void)type;
    (void)thread;
    (void)object;
    assert(g_reportCount < 8U);
    g_reports[g_reportCount].Error = error;
    snprintf(&g_reports[g_reportCount++].Text[0], sizeof(g_reports[0].Text), "%s", message);
}

/**
 * Checks a failed eglInitialize. eglGetError always gives EGL_NOT_INITIALIZED, as EGL sets it
 * after its last try. The error of each try only reaches the debug callback, so it is read
 * there. Each one must be EGL_NOT_INITIALIZED too. first and last are the texts of the first
 * and the third try. The second one is for Zink and always has the same text.
 */
static void
__InitializeFails(
    _In_ EGLDisplay  display,
    _In_ const char* first,
    _In_ const char* last)
{
    const char*                      expected[] = { first, "the Vali platform has no Zink driver", last };
    PFNEGLDEBUGMESSAGECONTROLKHRPROC control =
        (PFNEGLDEBUGMESSAGECONTROLKHRPROC)eglGetProcAddress("eglDebugMessageControlKHR");
    uint32_t                         i;

    assert(control != NULL && control(__OnReport, NULL) == EGL_SUCCESS);
    g_reportCount = 0;
    assert(!eglInitialize(display, NULL, NULL) && eglGetError() == EGL_NOT_INITIALIZED);
    assert(control(NULL, NULL) == EGL_SUCCESS);

    // The three tries, and the one of EGL itself.
    assert(g_reportCount == 4U);
    for (i = 0; i < 3U; i++) {
        assert(g_reports[i].Error == EGL_NOT_INITIALIZED);
        assert(strcmp(&g_reports[i].Text[0], expected[i]) == 0);
    }
}

/** How often a text is in the warnings that EGL logged. */
static uint32_t
__CountWarning(
    _In_ const char* text)
{
    const char* at = &g_machine.EglWarning[0];
    uint32_t    count = 0;

    while ((at = strstr(at, text)) != NULL) {
        at += strlen(text);
        count++;
    }
    return count;
}

#define __NO_SCREEN  "failed to create the screen"
#define __NO_DISPLAY "failed to open the display"
#define __NO_WAIT    "the display cannot wait on rendering"

/** The errors of the tries of a start that fails, on a Mesa build without a software driver. */
static void
__TestInitializeErrors(void)
{
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);

    MachineStart("egl-errors");
    g_machine.Graphics = OS_ENOENT;
    __InitializeFails(display, __NO_SCREEN, __NO_SCREEN);
    assert(g_machine.ScreenCreates == 1 && g_machine.SoftwareCreates == 1);
    assert(__CountWarning("vali: failed to create the V3D screen") == 1);
    assert(__CountWarning("vali: failed to create the software screen") == 1);

    g_machine.Graphics = OS_EOK;
    g_machine.DisplayDriver = OS_ENOENT;
    __InitializeFails(display, __NO_DISPLAY, __NO_SCREEN);
    assert(__CountWarning("vali: failed to open the display") == 1);

    g_machine.DisplayDriver = OS_EOK;
    g_machine.Fixture.Service->Info.Features = DISPLAY_FEATURE_UPDATE_ROWS;
    __InitializeFails(display, __NO_WAIT, __NO_SCREEN);
    assert(g_machine.Client == NULL);
    DriFrontendCheckReleased();

    // Another native display than the default one.
    display = eglGetDisplay((EGLNativeDisplayType)(uintptr_t)1);
    assert(display != EGL_NO_DISPLAY);
    __InitializeFails(display, "the native display must be EGL_DEFAULT_DISPLAY",
                      "the native display must be EGL_DEFAULT_DISPLAY");
    MachineStop();
}

/** A failed start leaves nothing behind, and is not tried with other renderers. */
static void
__TestInitializeFails(void)
{
    EGLDisplay           display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    struct __Application other;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    char                 line[64];
    uint32_t             warnings;

    // No graphics driver.
    MachineStart("egl-no-graphics");
    g_machine.Graphics = OS_ENOENT;
    assert(!eglInitialize(display, NULL, NULL) && eglGetError() == EGL_NOT_INITIALIZED);
    assert(g_machine.ScreenCreates == 1 && g_machine.Fixture.Handles.Count == 0);

    // No display driver. The screen is destroyed again.
    g_machine.Graphics = OS_EOK;
    g_machine.DisplayDriver = OS_ENOENT;
    assert(!eglInitialize(display, NULL, NULL) && eglGetError() == EGL_NOT_INITIALIZED);
    assert(g_machine.ScreenCreates == 2);
    DriFrontendCheckReleased();

    // Another client controls the display.
    g_machine.DisplayDriver = OS_EOK;
    DisplayTestConnect(&g_machine.Fixture, &peer);
    assert(DisplayTestOpen(&g_machine.Fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) ==
           OS_EOK);
    assert(!eglInitialize(display, NULL, NULL) && eglGetError() == EGL_NOT_INITIALIZED);
    DriFrontendCheckReleased();
    assert(DisplayTestClose(&g_machine.Fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(&g_machine.Fixture, &peer);
    (void)DisplayTestDeliverReported(&g_machine.Fixture, OS_ENOENT);

    // The next try works.
    __Initialize(&other);
    assert(eglTerminate(other.Display));
    MachineStop();

    // A display module that cannot wait on rendering. The display client opens it, and
    // the platform refuses it with one line that names the device, because the V3D
    // driver draws. The session is closed again, so the console gets the screen back.
    // The try with the software driver logs its own lines and opens no display.
    MachineStart("egl-no-wait");
    g_machine.Fixture.Service->Info.Features = DISPLAY_FEATURE_UPDATE_ROWS;
    warnings = g_machine.EglWarnings;
    snprintf(&line[0], sizeof(line), "display device %u cannot wait on rendering",
             g_machine.Fixture.Service->Info.DeviceId);
    assert(!eglInitialize(display, NULL, NULL) && eglGetError() == EGL_NOT_INITIALIZED);
    assert(g_machine.EglWarnings > warnings && __CountWarning(&line[0]) == 1);
    assert(g_machine.ScreenCreates == 1 && g_machine.Fixture.Handles.Count == 1);
    assert(g_machine.Client == NULL && g_machine.Fixture.Backend.CreateCalls == 0);
    DriFrontendCheckReleased();
    MachineStop();
}

/////////////////////////////////////////////////////////////////////////////
// The window.

/** The native window is the output index plus one, and an output has one window. */
static void
__TestNativeWindow(void)
{
    struct __Application application;
    EGLint               value;

    MachineStart("egl-native-window");
    __Initialize(&application);
    __CreateContext(&application);
    assert(eglCreateWindowSurface(application.Display, application.Config, 0, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_NATIVE_WINDOW);
    assert(eglCreateWindowSurface(application.Display, application.Config, 2, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_NATIVE_WINDOW);
    assert(g_machine.Fixture.Backend.CreateCalls == 0);
    assert(eglCreatePbufferSurface(application.Display, application.Config, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_MATCH);

    __CreateWindow(&application);
    assert(eglQuerySurface(application.Display, application.Surface, EGL_WIDTH, &value) && value == MACHINE_WIDTH);
    assert(eglQuerySurface(application.Display, application.Surface, EGL_HEIGHT, &value) && value == MACHINE_HEIGHT);

    // A second window is refused, also when the first one was destroyed but
    // is still current.
    MachineTraceClear();
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_ALLOC);
    assert(eglDestroySurface(application.Display, application.Surface));
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_ALLOC);
    __ExpectTrace("");
    assert(MachineLiveImages() == 2);

    assert(eglMakeCurrent(application.Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    // The black picture stays on the screen until the display is closed.
    assert(MachineLiveImages() == 1);
    __CreateWindow(&application);
    __End(&application);
}

/**
 * The first picture is black, although the memory of a new image is not, and
 * it is shown without the GPU. Each buffer is shared, imported and attached in
 * this order, and the application gets another buffer than the one on the
 * screen.
 */
static void
__TestFirstPicture(void)
{
    struct __Application application;

    MachineStart("egl-first-picture");
    __Initialize(&application);
    __CreateContext(&application);
    MachineTraceClear();
    __CreateWindow(&application);
    // Create, share, import, the device ID and attach, apply_state, and the
    // same steps for the back buffer, after a look at what arrived.
    __ExpectTrace("CsiqaApCsiqa");
    assert(g_machine.FirstPictureBlack == 1);
    assert(g_machine.Accepted == 0 && g_machine.Fixture.Backend.ApplyCalls == 1);
    assert(g_machine.Fixture.Backend.AttachCalls == 2);

    __Draw();
    assert(g_machine.WrongDraws == 0);
    __End(&application);
}

/** Each step of a buffer that fails is given back, and the window is refused. */
static void
__TestWindowFails(void)
{
    struct __Application application;
    uint32_t             step;

    MachineStart("egl-window-fails");
    __Initialize(&application);
    __CreateContext(&application);
    for (step = 0; step < 6; step++) {
        switch (step) {
            case 0: g_machine.Fixture.Backend.FailCreate = OS_EOOM; break;
            case 1: g_machine.Fixture.Backend.FailShare = OS_EOOM; break;
            case 2: g_driFrontendFault = DriFrontendFaultImport; break;
            case 3: g_driFrontendFault = DriFrontendFaultRenderPoint; break;
            case 4: g_machine.AttachStatus = OS_ETIMEOUT; break;
            case 5: g_machine.Fixture.Backend.FailApply = OS_EUNKNOWN; break;
        }
        assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
        assert(eglGetError() == EGL_BAD_ALLOC);
        assert(MachineLiveImages() == 0 && g_displayOsHost.LiveAttachments == 0);
        g_machine.AttachStatus = OS_EOK;
    }
    __CreateWindow(&application);
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// A frame.

/**
 * The order of a frame: flush, the render point, the wait for the frame before,
 * the present, and the next buffer. The render point is the job of the frame.
 */
static void
__TestFrameOrder(void)
{
    struct __Application application;

    __Start(&application, "egl-frame-order");
    __Draw();
    MachineTraceClear();
    __Swap(&application);
    // One wait for the black picture. The release of its buffer cannot have
    // come, so a third buffer is made.
    __ExpectTrace("FqWPpCsiqav");
    assert(g_machine.Accepted == 1);

    __Draw();
    MachineTraceClear();
    __Swap(&application);
    // The wait brought the presented event of the first frame. The release of
    // the black picture came with it and is read before a buffer is made.
    __ExpectTrace("FqWPppv");

    __Draw();
    MachineTraceClear();
    __Swap(&application);
    __ExpectTrace("FqWPppv");
    __End(&application);
}

/**
 * 200 frames of a fast GPU: one refresh for each frame, the sequence grows by
 * one, three buffers are enough, and none is drawn into while it is shown.
 */
static void
__TestPacing(void)
{
    struct __Application application;
    struct __SyncValues  before;
    struct __SyncValues  after;
    uint64_t             refreshes;
    uint32_t             i;

    __Start(&application, "egl-pacing");
    for (i = 0; i < 200; i++) {
        refreshes = g_machine.Refreshes;
        before = __ReadSync(&application);
        __Draw();
        __Swap(&application);
        after = __ReadSync(&application);
        assert(after.Sequence == before.Sequence + 1);
        if (i == 0) {
            // The black picture is a picture of the display and no frame.
            assert(before.Sequence == 0 && before.Time == 0 && after.Frames == 0);
        } else {
            assert(after.Frames == before.Frames + 1);
            // Making the third buffer in the first swap took a refresh, so the
            // second swap finds the first frame shown already.
            assert(g_machine.Refreshes == refreshes + (i == 1 ? 0 : 1));
            assert(after.Time - before.Time >= MACHINE_REFRESH_NS / 1000U);
        }
    }
    assert(g_machine.Fixture.Backend.CreateCalls == 3);
    assert(g_machine.Fixture.Backend.PresentCalls == 200);
    __End(&application);
}

/**
 * The application is held up inside a swap, after the display got the frame. The
 * swap may find that frame shown already when it looks for the next buffer. The
 * next swap then waits for nothing. In every case the frame before is on the
 * screen when a swap returns.
 */
static void
__TestHeldUpSwap(void)
{
    struct __Application application;
    struct __SyncValues  sync;
    uint32_t             early = 0;
    uint32_t             i;

    __Start(&application, "egl-held-up");
    g_machine.StallEvery = 7;
    g_machine.StallRefreshes = 2;
    for (i = 0; i < 100; i++) {
        __Draw();
        __Swap(&application);
        sync = __ReadSync(&application);
        assert(sync.Frames == i || sync.Frames == i + 1U);
        early += sync.Frames == i + 1U;
    }
    assert(early >= 14);
    assert(g_machine.Fixture.Backend.CreateCalls <= 4);
    __End(&application);
}

/**
 * A GPU that takes three refreshes for a frame: the swap returns while the job
 * still runs, and the display holds the frame until it ended.
 */
static void
__TestSlowRendering(void)
{
    struct __Application application;
    uint32_t             returnedEarly = 0;
    uint32_t             i;

    __Start(&application, "egl-slow");
    g_machine.JobRefreshes = 3;
    for (i = 0; i < 40; i++) {
        __Draw();
        __Swap(&application);
        returnedEarly += g_machine.Ended < g_machine.Accepted;
    }
    assert(returnedEarly == 40);
    assert(g_machine.Fixture.Backend.HeldCalls == 40);
    // No frame was shown before its job ended, so no warning of the service.
    assert(g_displayTestWarnings == 0);
    assert(g_machine.Fixture.Backend.CreateCalls <= 4);
    __End(&application);
}

/** A frame that the display holds is shown once its job ended, not before. */
static void
__TestRenderPoint(void)
{
    struct __Application             application;
    const struct DisplayTestStorage* black;

    __Start(&application, "egl-render-point");
    g_machine.JobRefreshes = 10;
    __Draw();
    __Swap(&application);
    black = MachineOnScreen();
    assert(black != NULL && g_machine.Ended == 0);
    while (g_machine.Ended == 0) {
        assert(MachineOnScreen() == black);
        MachineRefresh(1);
    }
    // The scaler takes the frame at the next refresh.
    assert(MachineOnScreen() == black);
    MachineRefresh(1);
    assert(MachineOnScreen() != black);
    assert(MachineOnScreen() == __NewestShown());
    __End(&application);
}

/** A swap without drawing shows the back buffer, whatever it holds. */
static void
__TestSwapWithoutDrawing(void)
{
    struct __Application application;
    uint32_t             i;

    __Start(&application, "egl-no-drawing");
    for (i = 0; i < 8; i++) {
        __Swap(&application);
    }
    assert(g_machine.Accepted == 0 && g_machine.Fixture.Backend.PresentCalls == 8);
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// The buffers.

/**
 * When the display does not release buffers, a window makes four and no more.
 * The next swap waits, and goes on with a buffer once one is released.
 */
static void
__TestBufferLimit(void)
{
    struct __Application application;
    uint64_t             start;
    uint32_t             warnings;
    uint32_t             errors;
    unsigned int         i;

    __Start(&application, "egl-limit");
    g_machine.Releases = MachineReleasesHeld;
    // The black picture, and three frames on top of it.
    for (i = 0; i < 2; i++) {
        __Draw();
        __Swap(&application);
    }
    assert(g_machine.Fixture.Backend.CreateCalls == 4);

    // Every buffer is presented or shown. The swap shows the frame, and then
    // finds no buffer before its deadline.
    __Draw();
    start = MachineNow();
    warnings = g_machine.EglWarnings;
    errors = g_v3dValiLogErrors;
    __SwapFails(&application, EGL_BAD_SURFACE);
    __ExpectOneLine(warnings, errors);
    assert(MachineNow() - start >= __DEADLINE_MIN_NS && MachineNow() - start <= __DEADLINE_MAX_NS);
    assert(g_machine.Fixture.Backend.CreateCalls == 4 && g_machine.Fixture.Backend.PresentCalls == 3);

    // Once buffers come back, the window goes on. The next drawing gets a
    // buffer that the display no longer uses.
    MachineSendReleases();
    __Draw();
    assert(g_machine.WrongDraws == 0 && __Count(MachineTraceSpare) == 0);
    __Swap(&application);
    __Draw();
    __Swap(&application);
    assert(g_machine.Fixture.Backend.CreateCalls == 4 && g_machine.Fixture.Backend.PresentCalls == 5);
    __End(&application);
}

/** A swap that found no buffer, and a swap without drawing after it. */
static void
__TestNoBackBuffer(void)
{
    struct __Application application;
    unsigned int         i;

    __Start(&application, "egl-no-back");
    g_machine.Releases = MachineReleasesHeld;
    for (i = 0; i < 2; i++) {
        __Draw();
        __Swap(&application);
    }
    __Draw();
    __SwapFails(&application, EGL_BAD_SURFACE);
    MachineSendReleases();
    // There is no frame to show, but the window has a buffer again.
    __SwapFails(&application, EGL_BAD_SURFACE);
    assert(g_machine.Fixture.Backend.PresentCalls == 3);
    __Swap(&application);
    __Draw();
    __Swap(&application);
    assert(g_machine.Fixture.Backend.PresentCalls == 5);
    __End(&application);
}

/**
 * Drawing while the window has no back buffer goes into the spare image. The
 * frame is not shown, and no drawing reaches a buffer that the display holds.
 */
static void
__TestSpareImage(void)
{
    struct __Application application;
    unsigned int         i;

    __Start(&application, "egl-spare");
    g_machine.Releases = MachineReleasesHeld;
    for (i = 0; i < 2; i++) {
        __Draw();
        __Swap(&application);
    }
    __Draw();
    __SwapFails(&application, EGL_BAD_SURFACE);
    MachineTraceClear();
    __Draw();
    __Draw();
    assert(__Count(MachineTraceSpare) == 1 && g_machine.WrongDraws == 0);
    __SwapFails(&application, EGL_BAD_SURFACE);
    // Also after that swap, which found no buffer either.
    __Draw();
    assert(__Count(MachineTraceSpare) == 1 && g_machine.WrongDraws == 0);
    assert(__Count(MachineTracePresent) == 0);

    MachineSendReleases();
    __SwapFails(&application, EGL_BAD_SURFACE);
    __Draw();
    __Swap(&application);
    assert(g_machine.Fixture.Backend.PresentCalls == 4);
    __End(&application);
}

/** A third buffer that cannot be made fails the swap that needed it. */
static void
__TestBufferFails(void)
{
    struct __Application application;

    __Start(&application, "egl-buffer-fails");
    __Draw();
    g_machine.Fixture.Backend.FailCreate = OS_EOOM;
    __SwapFails(&application, EGL_BAD_ALLOC);
    // The frame itself was shown.
    assert(g_machine.Fixture.Backend.PresentCalls == 1);
    __Draw();
    __Swap(&application);
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// Deadlines and refused frames.

/**
 * The scaler stops: the swap fails at its deadline and gives nothing to the
 * display. When the scaler runs again, a later swap shows the same frame. It
 * asks the display first, which still has the frame before.
 */
static void
__TestPresentedDeadline(void)
{
    struct __Application application;
    uint64_t             start;
    uint32_t             frames;
    uint32_t             warnings;
    uint32_t             errors;

    __Start(&application, "egl-deadline");
    __Draw();
    __Swap(&application);
    MachineRefresh(2);
    __Draw();
    __Swap(&application);
    g_machine.Scaler = MachineScalerStopped;

    __Draw();
    MachineTraceClear();
    start = MachineNow();
    warnings = g_machine.EglWarnings;
    errors = g_v3dValiLogErrors;
    __SwapFails(&application, EGL_BAD_SURFACE);
    __ExpectOneLine(warnings, errors);
    assert(MachineNow() - start >= __DEADLINE_MIN_NS && MachineNow() - start <= __DEADLINE_MAX_NS);
    assert(__Count(MachineTracePresent) == 0 && __Count(MachineTraceInvalidate) == 0);

    g_machine.Scaler = MachineScalerRuns;
    frames = g_machine.Fixture.Backend.PresentCalls;
    MachineTraceClear();
    __Swap(&application);
    __ExpectTrace("FqpPWPppv");
    assert(g_machine.Fixture.Backend.PresentCalls == frames + 1);

    // From here on a swap waits first again.
    __Draw();
    MachineTraceClear();
    __Swap(&application);
    __ExpectTrace("FqWPppv");
    __End(&application);
}

/** A frame whose job the graphics service never got is refused by the display. */
static void
__TestRefusedFrame(void)
{
    struct __Application application;

    __Start(&application, "egl-refused");
    __Draw();
    g_driFrontendFault = DriFrontendFaultSubmitLost;
    __SwapFails(&application, EGL_BAD_SURFACE);
    assert(g_machine.Fixture.Backend.PresentCalls == 0);

    // The buffer stays the back buffer, and the next frame replaces it.
    __Draw();
    __Swap(&application);
    assert(g_machine.Fixture.Backend.PresentCalls == 1);

    __Draw();
    g_driFrontendFault = DriFrontendFaultRenderPoint;
    __SwapFails(&application, EGL_BAD_SURFACE);
    __Swap(&application);
    __End(&application);
}

/**
 * The hardware refuses a frame that the display held. The display releases the
 * buffer without a presented event, and the window goes on.
 */
static void
__TestDroppedFrame(void)
{
    struct __Application application;
    struct __SyncValues  before;
    struct __SyncValues  after;

    __Start(&application, "egl-dropped");
    g_machine.JobRefreshes = 2;
    __Draw();
    __Swap(&application);
    __Draw();
    __Swap(&application);
    before = __ReadSync(&application);
    g_machine.Fixture.Backend.FailPresent = OS_EUNKNOWN;
    __Draw();
    __Swap(&application);
    after = __ReadSync(&application);
    // The dropped frame has no sequence number and counts as no frame.
    assert(after.Sequence == before.Sequence && after.Frames == before.Frames);
    __Draw();
    __Swap(&application);
    assert(__ReadSync(&application).Sequence == before.Sequence + 1);
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// Lost answers.

/** Three frames, so the window has three buffers and the display runs. */
static void
__StartFrames(
    _Out_ struct __Application* application,
    _In_  const char*           suite)
{
    uint32_t i;

    __Start(application, suite);
    for (i = 0; i < 3; i++) {
        __Draw();
        __Swap(application);
    }
}

/** 20 frames of a window that works, one after each refresh. */
static void
__ExpectWorks(
    _In_ const struct __Application* application)
{
    struct __SyncValues before;
    struct __SyncValues after;
    uint32_t            i;

    for (i = 0; i < 20; i++) {
        before = __ReadSync(application);
        __Draw();
        MachineTraceClear();
        __Swap(application);
        assert(__Count(MachineTracePresent) == 1);
        after = __ReadSync(application);
        // The first swap of a window sees the black picture, which is no frame.
        assert(before.Sequence == 0 || after.Sequence - before.Sequence == after.Frames - before.Frames);
    }
    assert(g_machine.WrongDraws == 0 && g_machine.ClientWaits == 0);
    assert(MachineLiveImages() <= 4);
}

/** A window that is lost: one line gave the reason, and nothing waits. */
static void
__ExpectLost(
    _In_ struct __Application* application,
    _In_ uint32_t              warnings)
{
    uint64_t now = MachineNow();
    uint32_t i;

    assert(g_machine.EglWarnings == warnings + 1U);
    MachineTraceClear();
    for (i = 0; i < 3; i++) {
        __Draw();
        __SwapFails(application, EGL_BAD_NATIVE_WINDOW);
    }
    // Neither the drawing nor the swap calls the display. EGL refuses the
    // swap before the platform sees it.
    assert(__Count(MachineTraceFlush) == 0);
    assert(__Count(MachineTracePresent) + __Count(MachineTraceWait) + __Count(MachineTracePoll) +
           __Count(MachineTraceCreate) == 0);
    assert(MachineNow() == now && g_machine.WrongDraws == 0);
}

/**
 * Ends the application of a lost window. Both calls return, in the time the
 * close may take, and a new start works.
 */
static void
__EndLost(
    _InOut_ struct __Application* application)
{
    uint64_t start = MachineNow();
    uint32_t warnings = g_machine.EglWarnings;

    assert(eglMakeCurrent(application->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroySurface(application->Display, application->Surface));
    // The display stays lost for a new window.
    assert(eglCreateWindowSurface(application->Display, application->Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_NATIVE_WINDOW);
    assert(eglDestroyContext(application->Display, application->Context));
    assert(eglTerminate(application->Display));
    assert(MachineNow() - start <= __DEADLINE_MAX_NS);
    assert(g_machine.EglWarnings == warnings);
}

/** The program starts again, on the same machine. */
static void
__StartAgain(
    _InOut_ struct __Application* application)
{
    __Initialize(application);
    __CreateContext(application);
    __CreateWindow(application);
    __ExpectWorks(application);
}

/** When a frame whose answer was lost gets on the screen. */
enum __LostFrameShown {
    /** After the display refused the next frame because of it. */
    __LostFrameShownLater,
    /** Before the next swap. */
    __LostFrameShownBefore,
    /** While the next frame is on its way to the display. */
    __LostFrameShownMeanwhile
};

static void
__RefreshOnce(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    (void)fixture;
    (void)context;
    MachineRefresh(1);
}

/**
 * The display takes a frame, but hangs so long that the client gives up on the
 * answer. The swap fails, and the application draws into another buffer. The
 * display shows the frame later.
 */
static void
__LostPresentTaken(
    _In_ enum __LostFrameShown shown)
{
    struct __Application             application;
    const struct DisplayTestStorage* lost;
    uint32_t                         presents;

    __StartFrames(&application, "egl-lost-taken");
    __Draw();
    presents = g_machine.Fixture.Backend.PresentCalls;
    g_machine.HangAt = MachineTracePresent;
    __SwapFails(&application, EGL_BAD_SURFACE);
    assert(g_machine.Fixture.Backend.PresentCalls == presents);

    // The driver runs again and handles the call.
    MachineSetDriver(MachineDisplayDriverRuns);
    DisplayMesaPumpServer(100);
    assert(g_machine.Fixture.Backend.PresentCalls == presents + 1);
    lost = __NewestShown();
    __Draw();
    assert(g_machine.WrongDraws == 0);
    if (shown == __LostFrameShownBefore) {
        MachineRefresh(3);
        assert(MachineOnScreen() == lost);
    } else if (shown == __LostFrameShownMeanwhile) {
        g_displayMesa.BeforeServe = __RefreshOnce;
    }
    MachineTraceClear();
    __Swap(&application);
    // The second swap asks first. A frame that waits is waited for.
    assert(__Count(MachineTracePresent) == (shown == __LostFrameShownLater ? 2 : 1));
    assert(__NewestShown() != lost);
    __ExpectWorks(&application);
    __End(&application);
}

/** The display hangs, and refuses the frame when it handles the call. */
static void
__TestLostPresentRefused(void)
{
    struct __Application application;
    uint32_t             presents;

    __StartFrames(&application, "egl-lost-refused");
    __Draw();
    presents = g_machine.Fixture.Backend.PresentCalls;
    g_driFrontendFault = DriFrontendFaultSubmitLost;
    g_machine.HangAt = MachineTracePresent;
    __SwapFails(&application, EGL_BAD_SURFACE);
    MachineSetDriver(MachineDisplayDriverRuns);
    DisplayMesaPumpServer(100);
    assert(g_machine.Fixture.Backend.PresentCalls == presents);

    // No presented event ever comes for it. The next swap does not wait for
    // one, and the buffer is used again.
    __Draw();
    MachineTraceClear();
    __Swap(&application);
    assert(__Count(MachineTracePresent) == 1 && __Count(MachineTraceWait) == 0);
    __ExpectWorks(&application);
    __End(&application);
}

/**
 * The answer to the first picture is lost. The display takes the picture 4
 * seconds after the call, so there is no window. The next try works at once.
 */
static void
__TestLostFirstPicture(void)
{
    struct __Application application;

    MachineStart("egl-lost-apply");
    __Initialize(&application);
    __CreateContext(&application);
    g_machine.HangAt = MachineTraceApply;
    g_machine.HangRefreshes = 240;
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_ALLOC);
    assert(g_machine.Fixture.Backend.ApplyCalls == 1);
    __CreateWindow(&application);
    __ExpectWorks(&application);
    __End(&application);

    // A driver that does not answer the release either is given up.
    MachineStart("egl-lost-apply-2");
    __Initialize(&application);
    __CreateContext(&application);
    g_machine.HangAt = MachineTraceApply;
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_NATIVE_WINDOW);
    assert(eglDestroyContext(application.Display, application.Context));
    assert(eglTerminate(application.Display));
    MachineStop();
}

/**
 * The window fails after the first picture was given to the display. The next
 * try comes at once, and the display takes its first picture.
 */
static void
__TestWindowAgain(void)
{
    struct __Application application;

    MachineStart("egl-window-again");
    __Initialize(&application);
    __CreateContext(&application);
    g_machine.FailCreateAt = 2;
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_ALLOC);
    assert(g_machine.Fixture.Backend.ApplyCalls == 1);
    __CreateWindow(&application);
    assert(g_machine.Fixture.Backend.ApplyCalls == 2);
    __ExpectWorks(&application);
    __End(&application);
}

/** Setting the mode takes the display 1.6 seconds, and then it answers. */
static void
__TestSlowModeSwitch(void)
{
    struct __Application application;

    MachineStart("egl-slow-switch");
    __Initialize(&application);
    __CreateContext(&application);
    g_machine.SwitchRefreshes = 96;
    __CreateWindow(&application);
    assert(g_machine.Fixture.Backend.ApplyCalls == 1);
    __ExpectWorks(&application);
    __End(&application);
}

/**
 * Another client shows a picture and ends. The scaler stops before it takes the
 * list that turns the output off, so that list stays pending.
 */
static void
__OtherClientEnds(void)
{
    struct DisplayTestFixture*         fixture = &g_machine.Fixture;
    struct ctt_displayimagedescription description = DisplayTestDescription(MACHINE_WIDTH, MACHINE_HEIGHT);
    struct DisplayTestPeer             peer;
    struct ctt_displaysessionref       session;
    struct ctt_displayobjectref        image;
    struct ctt_displaystate            state;
    struct sys_grant_token             token;
    uint64_t                           size;

    DisplayTestConnect(fixture, &peer);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestCreateImage(fixture, &peer, &session, 1, &description, &image, &token, &size) == OS_EOK);
    state = DisplayTestShowState(0, &image);
    assert(DisplayTestApplyState(fixture, &peer, &session, 0, &state) == OS_EOK);
    MachineRefresh(1);
    g_machine.Scaler = MachineScalerStopped;
    assert(DisplayTestClose(fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(fixture, &peer);
    assert(DisplayTestDeliverReported(fixture, OS_ENOENT) == 1);
}

/** The list of another client is pending for half a second. The window waits for it. */
static void
__TestWindowWhileBusy(void)
{
    struct __Application application;
    uint64_t             start;

    MachineStart("egl-window-busy");
    __OtherClientEnds();
    g_machine.ScalerStopRefreshes = 30;
    start = MachineNow();
    __Initialize(&application);
    __CreateContext(&application);
    assert(g_machine.Fixture.Backend.ApplyCalls == 2);
    __CreateWindow(&application);
    assert(g_machine.Fixture.Backend.ApplyCalls == 3);
    assert(MachineNow() - start >= 30U * MACHINE_REFRESH_NS && MachineNow() - start < 40U * MACHINE_REFRESH_NS);
    __ExpectWorks(&application);
    __End(&application);
}

/**
 * The list of another client is never taken. The window fails after 3 seconds, and
 * does not wait for a picture that the display never got. The display did answer,
 * so nothing is lost, and the next try works once the scaler runs.
 */
static void
__TestWindowBusyTooLong(void)
{
    struct __Application application;
    uint64_t             start;
    uint32_t             warnings;

    MachineStart("egl-window-busy-long");
    __OtherClientEnds();
    __Initialize(&application);
    __CreateContext(&application);
    warnings = g_machine.EglWarnings;
    start = MachineNow();
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_ALLOC);
    assert(MachineNow() - start >= __DEADLINE_MIN_NS && MachineNow() - start <= __DEADLINE_MAX_NS);
    // Only the line of EGL for the failed call.
    assert(g_machine.EglWarnings <= warnings + 1U);
    assert(g_machine.Fixture.Backend.ApplyCalls == 2);

    g_machine.Scaler = MachineScalerRuns;
    __CreateWindow(&application);
    __ExpectWorks(&application);
    __End(&application);
}

/** Checks the size that EGL reports for the window. */
static void
__ExpectSize(
    _In_ const struct __Application* application,
    _In_ EGLint                      width,
    _In_ EGLint                      height)
{
    EGLint value = 0;

    assert(eglQuerySurface(application->Display, application->Surface, EGL_WIDTH, &value) && value == width);
    assert(eglQuerySurface(application->Display, application->Surface, EGL_HEIGHT, &value) && value == height);
}

/**
 * Another monitor brings a new list while a window exists. The window keeps its
 * mode, also for a buffer that is made later. The next window of the same EGL
 * display has the mode of the new list, and shows it at the first try.
 */
static void
__TestWindowAfterNewList(void)
{
    struct __Application application;

    __Start(&application, "egl-new-list");
    MachineChangeMode(1280, 720, 50000);
    __ExpectWorks(&application);
    __ExpectSize(&application, MACHINE_WIDTH, MACHINE_HEIGHT);
    assert(g_machine.Creates > 2 && __NewestShown()->Size >= (uint64_t)MACHINE_WIDTH * 4U * MACHINE_HEIGHT);

    __DestroyWindow(&application);
    g_machine.FirstPictureBlack = 0;
    __CreateWindow(&application);
    __ExpectSize(&application, 1280, 720);
    assert(g_machine.FirstPictureBlack == 1 && g_machine.Fixture.Backend.ApplyCalls == 2);
    __ExpectWorks(&application);
    __End(&application);
}

/**
 * The monitor prefers the second mode of its list. The window has that mode, and the
 * display shows it at the first try.
 */
static void
__TestWindowInPreferredMode(void)
{
    struct __Application application;
    struct DisplayMode*  modes = g_machine.Fixture.Backend.Modes[0];

    MachineStart("egl-preferred");
    MachineChangeMode(800, 600, 60000);
    modes[0].Flags = 0;
    modes[1] = (struct DisplayMode) {
        .Width = 1280, .Height = 720, .RefreshRate = 50000, .Flags = DISPLAY_MODE_PREFERRED
    };
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 2;
    __Initialize(&application);
    __CreateContext(&application);
    __CreateWindow(&application);
    __ExpectSize(&application, 1280, 720);
    assert(DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0)->ModeIndex == 1);
    assert(g_machine.FirstPictureBlack == 1 && g_machine.Fixture.Backend.ApplyCalls == 1);
    __ExpectWorks(&application);
    __End(&application);
}

/** The display cannot give a mode for the window. Nothing is made. */
static void
__TestWindowWithoutMode(void)
{
    struct __Application application;

    MachineStart("egl-no-mode");
    __Initialize(&application);
    __CreateContext(&application);
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 0;
    assert(eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_ALLOC && g_machine.Creates == 0);
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 1;
    __CreateWindow(&application);
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// Lost windows.

/**
 * Presents that the platform did not make, with the test as a second caller of
 * the platform's display. The service and the client are the real ones.
 */
static void
__PresentBehindThePlatform(
    _In_ uint32_t image)
{
    MachineRefresh(1);
    assert(vali_display_present_rendered(g_machine.Client, image, 0, MachineNow() + UINT64_C(1000000000)) == OS_EOK);
    MachineRefresh(1);
}

/**
 * The client keeps 32 events and loses the next one. The platform reads them in
 * every swap, so only another caller of its display makes that many.
 */
static void
__TestLostEvents(void)
{
    struct __Application application;
    uint32_t             warnings;
    uint32_t             i;

    __StartFrames(&application, "egl-lost-events");
    MachineRefresh(2);
    for (i = 0; i < VALI_DISPLAY_EVENTS; i++) {
        __PresentBehindThePlatform(1U + i % 2U);
    }
    // The client learns of the events in its next call.
    warnings = g_machine.EglWarnings;
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    __ExpectLost(&application, warnings);
    __EndLost(&application);
    __StartAgain(&application);
    __End(&application);
}

/**
 * The display shows the back buffer, which the platform did not give to it. The
 * platform never causes that: a call that may show a buffer moves it out of the
 * state BACK. So a presented event comes for a buffer that is not in the state
 * PRESENTED, and the window no longer knows what the screen shows. It is lost
 * when a swap reads that event, which takes a few swaps.
 */
static void
__TestUnexpectedEvent(void)
{
    struct __Application application;
    uint32_t             warnings;
    uint32_t             swaps;

    __StartFrames(&application, "egl-unexpected");
    MachineRefresh(2);
    __Draw();
    __PresentBehindThePlatform(DriFrontendBackImage());
    warnings = g_machine.EglWarnings;
    for (swaps = 0; eglSwapBuffers(application.Display, application.Surface) ||
                    eglGetError() != EGL_BAD_NATIVE_WINDOW; swaps++) {
        assert(swaps < 3);
        MachineRefresh(1);
        __Draw();
    }
    __ExpectLost(&application, warnings);
    __EndLost(&application);
    __StartAgain(&application);
    __End(&application);
}

/** The process of the display driver ends while a window draws. */
static void
__TestDisplayDriverEnds(void)
{
    struct __Application application;
    uint32_t             warnings;

    // The last frame was shown, so the swap finds out at its call.
    __StartFrames(&application, "egl-display-ends");
    MachineRefresh(2);
    DisplayMesaPumpServer(0);
    __Draw();
    __Swap(&application);
    MachineRefresh(2);
    __Draw();
    MachineSetDriver(MachineDisplayDriverGone);
    warnings = g_machine.EglWarnings;
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    __ExpectLost(&application, warnings);
    __EndLost(&application);
    MachineStop();

    // The last frame was not shown. The first swap waits for its event until
    // the deadline, and the second one finds out.
    __StartFrames(&application, "egl-display-ends-2");
    MachineSetDriver(MachineDisplayDriverGone);
    __Draw();
    __SwapFails(&application, EGL_BAD_SURFACE);
    warnings = g_machine.EglWarnings;
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    __ExpectLost(&application, warnings);
    __EndLost(&application);
    MachineStop();

    // A new driver has a new service. The program starts again.
    MachineStart("egl-display-new");
    __StartAgain(&application);
    __End(&application);
}

/** A display driver that hangs and never answers again. */
static void
__TestDisplayDriverHangs(void)
{
    struct __Application application;
    uint32_t             warnings;
    uint64_t             start;

    __StartFrames(&application, "egl-display-hangs");
    MachineRefresh(2);
    __Draw();
    g_machine.HangAt = MachineTracePresent;
    __SwapFails(&application, EGL_BAD_SURFACE);
    __Draw();
    warnings = g_machine.EglWarnings;
    start = MachineNow();
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    assert(MachineNow() - start <= __DEADLINE_MAX_NS);
    __ExpectLost(&application, warnings);
    g_machine.CloseAnswer = OS_EBUSY;
    __EndLost(&application);
    MachineStop();
}

/** The graphics driver ends: the display refuses frames that it cannot know. */
static void
__TestGraphicsDriverEnds(void)
{
    struct __Application application;
    uint32_t             warnings;

    __StartFrames(&application, "egl-graphics-ends");
    g_machine.Graphics = OS_ENOENT;
    __Draw();
    __SwapFails(&application, EGL_BAD_SURFACE);
    __Draw();
    warnings = g_machine.EglWarnings;
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    assert(g_machine.EglWarnings == warnings + 1U);
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    __EndLost(&application);
    MachineRestartGraphics();
    __StartAgain(&application);
    __End(&application);
}

/**
 * The record of the graphics session tells of another session, which is what the
 * display module reports for a record that is broken (BcmDisplay Read in
 * bcm-display/module/render.c). The display drops the source for good.
 */
static void
__TestRenderSourceLost(void)
{
    struct __Application application;
    uint32_t             warnings;
    uint32_t             i;

    __StartFrames(&application, "egl-source-lost");
    __Draw();
    for (i = 0; i < g_machine.Fixture.Backend.SourceCount; i++) {
        g_machine.Fixture.Backend.Sources[i].Progress.SessionGeneration = 0;
    }
    warnings = g_machine.EglWarnings;
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    __ExpectLost(&application, warnings);
    __EndLost(&application);
    __StartAgain(&application);
    __End(&application);
}

/** The reasons of a window that is lost because of the graphics driver. */
static void
__TestGraphicsReasons(void)
{
    struct __Application application;
    uint32_t             i;

    __StartFrames(&application, "egl-reason-jobs");
    for (i = 0; i < 2U; i++) {
        __Draw();
        g_driFrontendFault = DriFrontendFaultSubmitLost;
        __SwapFails(&application, i == 0 ? EGL_BAD_SURFACE : EGL_BAD_NATIVE_WINDOW);
    }
    assert(__CountWarning("the window is lost: the graphics driver takes no jobs") == 1);
    __EndLost(&application);
    __StartAgain(&application);

    __Draw();
    for (i = 0; i < g_machine.Fixture.Backend.SourceCount; i++) {
        g_machine.Fixture.Backend.Sources[i].Progress.SessionGeneration = 0;
    }
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    assert(__CountWarning("the window is lost: the display lost the graphics session") == 1);
    __EndLost(&application);
    MachineStop();
}

/** eglSwapInterval takes every value and keeps 1. */
static void
__TestSwapInterval(void)
{
    static const EGLint  intervals[] = { 0, 1, 2, 1000, -1 };
    struct __Application application;
    uint64_t             refreshes;
    uint32_t             i;
    uint32_t             j;

    __StartFrames(&application, "egl-interval");
    for (i = 0; i < sizeof(intervals) / sizeof(intervals[0]); i++) {
        assert(eglSwapInterval(application.Display, intervals[i]) && eglGetError() == EGL_SUCCESS);
        for (j = 0; j < 5; j++) {
            refreshes = g_machine.Refreshes;
            __Draw();
            __Swap(&application);
            assert(g_machine.Refreshes == refreshes + 1);
        }
    }
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// The end.

/**
 * Destroying a window shows its last frame, then gives the images back: in the
 * driver first. A new window of the same display works.
 */
static void
__TestDestroyWindow(void)
{
    struct __Application             application;
    const struct DisplayTestStorage* last;

    __Start(&application, "egl-destroy");
    __Draw();
    __Swap(&application);
    __Draw();
    __Swap(&application);
    last = __NewestShown();
    MachineTraceClear();
    __DestroyWindow(&application);
    __ExpectTrace("WDRDRDR");
    assert(MachineOnScreen() == last && MachineLiveImages() == 1);

    __CreateWindow(&application);
    __Draw();
    __Swap(&application);
    __Draw();
    __Swap(&application);
    __End(&application);
}

/** eglTerminate with a window that still exists and a frame that is held. */
static void
__TestTerminate(void)
{
    struct __Application             application;
    const struct DisplayTestList*    newest;
    uint32_t                         round;

    for (round = 0; round < 3; round++) {
        __Start(&application, "egl-terminate");
        g_machine.JobRefreshes = 4;
        __Draw();
        __Swap(&application);
        assert(eglMakeCurrent(application.Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
        assert(eglTerminate(application.Display));

        // The last list turned the output off, and the session is gone.
        newest = DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0);
        assert(newest->Storage == NULL);
        assert(g_machine.Fixture.Backend.PresentCalls == 1);
        assert(g_machine.Fixture.Handles.Handles[0].Resource == DisplayTestResourceReported);
        MachineStop();
    }
}

/**
 * eglTerminate while the scaler takes nothing any more. It ends within its
 * deadlines. The end of the session handle then ends the session, once the
 * scaler took the frame, and a new start works.
 */
static void
__TestTerminateUnshown(void)
{
    struct __Application application;
    uint64_t             start;

    __StartFrames(&application, "egl-terminate-unshown");
    g_machine.Scaler = MachineScalerStopped;
    assert(eglMakeCurrent(application.Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    start = MachineNow();
    assert(eglTerminate(application.Display));
    assert(MachineNow() - start >= __DEADLINE_MIN_NS && MachineNow() - start <= 2U * __DEADLINE_MAX_NS);
    assert(g_machine.Client == NULL);
    DisplayOsHostCheckReleased();
    DriFrontendCheckReleased();

    g_machine.Scaler = MachineScalerRuns;
    MachineRefresh(1);
    assert(DisplayServiceCollect(g_machine.Fixture.Service) == OS_EOK);
    MachineRefresh(1);
    assert(DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0)->Storage == NULL);
    __StartAgain(&application);
    __End(&application);
}

/**
 * eglTerminate with a window that is current. EGL keeps the window until it is
 * released, by eglMakeCurrent or by eglReleaseThread. The display closes then.
 */
static void
__TestTerminateCurrent(void)
{
    struct __Application application;
    uint32_t             round;

    MachineStart("egl-terminate-current");
    for (round = 0; round < 2; round++) {
        __Initialize(&application);
        __CreateContext(&application);
        __CreateWindow(&application);
        __ExpectWorks(&application);
        MachineTraceClear();
        assert(eglTerminate(application.Display));
        __ExpectTrace("");
        assert(!eglSwapBuffers(application.Display, application.Surface));
        assert(eglGetError() == EGL_NOT_INITIALIZED);
        __Draw();
        if (round == 0) {
            assert(eglMakeCurrent(application.Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
        } else {
            assert(eglReleaseThread());
        }
        assert(__Count(MachineTraceClose) == 1 && g_machine.Client == NULL);
        MachineRefresh(2);
        assert(DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0)->Storage == NULL);
    }
    assert(g_machine.WrongDraws == 0);
    MachineStop();
}

/**
 * The context still holds the last buffer of a destroyed window in the driver.
 * The display has let go of it. A new window works all the same, and the old
 * buffer goes when the context gets the new window.
 */
static void
__TestContextHoldsBuffer(void)
{
    struct __Application application;

    __StartFrames(&application, "egl-context-holds");
    __Draw();
    __DestroyWindow(&application);
    assert(DriFrontendImports() == 1);
    // Only the picture on the screen is left in the display.
    assert(MachineLiveImages() == 1);
    application.Surface = eglCreateWindowSurface(application.Display, application.Config, __WINDOW, NULL);
    assert(application.Surface != EGL_NO_SURFACE && DriFrontendImports() == 3);
    assert(eglMakeCurrent(application.Display, application.Surface, application.Surface, application.Context));
    assert(DriFrontendImports() == 2);
    __ExpectWorks(&application);

    // Without a new window the context's end frees it.
    __DestroyWindow(&application);
    assert(DriFrontendImports() == 1);
    assert(eglDestroyContext(application.Display, application.Context));
    assert(DriFrontendImports() == 0);
    assert(eglTerminate(application.Display));
    MachineStop();
}

/////////////////////////////////////////////////////////////////////////////
// The software mode.

// A small mode whose rows end before the next one begins: 400 bytes of 448.
#define __SOFT_WIDTH  100U
#define __SOFT_HEIGHT 20U
#define __SOFT_STRIDE 112U

/** The pixel of a frame. Every row, every column and every frame differ. */
static uint32_t
__SoftPixel(
    _In_ uint32_t frame,
    _In_ uint32_t x,
    _In_ uint32_t y)
{
    return ((frame & 0xFFU) << 16) | ((y & 0xFFU) << 8) | (x & 0xFFU);
}

/** Draws a frame with the software driver. */
static void
__SoftDraw(
    _In_ uint32_t frame)
{
    struct DriFrontendTarget* target = DriFrontendDraw();
    uint32_t                  x;
    uint32_t                  y;

    assert(target != NULL && target->Width == __SOFT_WIDTH && target->Height == __SOFT_HEIGHT);
    for (y = 0; y < target->Height; y++) {
        for (x = 0; x < target->Width; x++) {
            target->Pixels[y * target->Width + x] = __SoftPixel(frame, x, y);
        }
    }
}

/**
 * The newest picture that the display got holds a frame in its first columns and rows, and
 * nothing was written past them.
 */
static void
__ExpectFrame(
    _In_ uint32_t frame,
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    const uint32_t* pixels = MachinePixels(__NewestShown());
    uint32_t        x;
    uint32_t        y;

    assert(pixels != NULL);
    for (y = 0; y < __SOFT_HEIGHT; y++) {
        for (x = 0; x < __SOFT_STRIDE; x++) {
            uint32_t pixel = pixels[y * __SOFT_STRIDE + x];
            bool     copied = x < width && y < height;

            // An image holds the pattern of new memory, or black after a first picture.
            if (copied ? pixel != __SoftPixel(frame, x, y) : pixel != 0xCCCCCCCCU && pixel != 0) {
                fprintf(stderr, "frame %u, pixel %u,%u is 0x%08x\n", frame, x, y, pixel);
                abort();
            }
        }
    }
}

/** A machine without a graphics driver, with a display as fb-display. */
static void
__SoftMachine(
    _In_ const char* suite)
{
    MachineStartCopying(suite);
    MachineChangeMode(__SOFT_WIDTH, __SOFT_HEIGHT, 60000);
    g_machine.Graphics = OS_ENOENT;
    g_machine.Software = MachineSoftwareBuilt;
}

static void
__SoftStart(
    _Out_ struct __Application* application,
    _In_  const char*           suite)
{
    __SoftMachine(suite);
    __Initialize(application);
    __CreateContext(application);
    __CreateWindow(application);
}

/** Frames from first on. Each one must reach the display. */
static void
__SoftFrames(
    _In_ const struct __Application* application,
    _In_ uint32_t                    first,
    _In_ uint32_t                    count)
{
    uint32_t i;

    for (i = first; i < first + count; i++) {
        __SoftDraw(i);
        __Swap(application);
        __ExpectFrame(i, __SOFT_WIDTH, __SOFT_HEIGHT);
    }
    assert(g_machine.WrongDraws == 0);
}

/**
 * Without a graphics driver, eglInitialize looks for one once and then makes the software
 * screen. The configurations are those of the V3D mode.
 */
static void
__TestSoftInitialize(void)
{
    struct __Application application;
    EGLint               count = 0;

    __SoftMachine("egl-soft-start");
    __Initialize(&application);
    assert(g_machine.ScreenCreates == 1 && g_machine.SoftwareCreates == 1);
    assert(g_machine.Fixture.Handles.Count == 1);
    assert(eglGetConfigs(application.Display, NULL, 0, &count) && count == 2);
    assert(strstr(eglQueryString(application.Display, EGL_EXTENSIONS), "EGL_CHROMIUM_sync_control") != NULL);
    assert(DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0) == NULL);
    assert(eglTerminate(application.Display));
    MachineStop();

    // Without a display driver the software start fails too, and leaves nothing behind.
    __SoftMachine("egl-soft-no-display");
    g_machine.DisplayDriver = OS_ENOENT;
    __InitializeFails(eglGetDisplay(EGL_DEFAULT_DISPLAY), __NO_SCREEN, __NO_DISPLAY);
    assert(g_machine.ScreenCreates == 1 && g_machine.SoftwareCreates == 1);
    DriFrontendCheckReleased();
    MachineStop();
}

/** A graphics driver that was found is never replaced by the software driver. */
static void
__TestSoftNextToGraphics(void)
{
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);

    // It gives no screen.
    __SoftMachine("egl-soft-next-1");
    g_machine.Graphics = OS_EUNKNOWN;
    __InitializeFails(display, __NO_SCREEN, __NO_SCREEN);
    assert(g_machine.Fixture.Handles.Count == 0);
    DriFrontendCheckReleased();
    MachineStop();

    // The display cannot wait for it. The software driver could draw there.
    __SoftMachine("egl-soft-next-2");
    g_machine.Graphics = OS_EOK;
    __InitializeFails(display, __NO_WAIT, __NO_SCREEN);
    assert(g_machine.Fixture.Handles.Count == 1 && g_machine.Client == NULL);
    DriFrontendCheckReleased();
    MachineStop();
}

/**
 * The order of a frame: the wait for the picture before, the copy, the plain present, and the
 * next buffer. Nothing of it is for a graphics driver. The first picture is black.
 */
static void
__TestSoftFrame(void)
{
    struct __Application application;

    __SoftMachine("egl-soft-frame");
    __Initialize(&application);
    __CreateContext(&application);
    MachineTraceClear();
    __CreateWindow(&application);
    __ExpectTrace("CApC");
    assert(g_machine.FirstPictureBlack == 1);

    __SoftDraw(1);
    MachineTraceClear();
    __Swap(&application);
    __ExpectTrace("WBnpCv");
    __ExpectFrame(1, __SOFT_WIDTH, __SOFT_HEIGHT);

    __SoftDraw(2);
    MachineTraceClear();
    __Swap(&application);
    __ExpectTrace("WBnppv");
    __ExpectFrame(2, __SOFT_WIDTH, __SOFT_HEIGHT);

    assert(g_machine.Fixture.Backend.AttachCalls == 0 && g_machine.Accepted == 0);
    assert(DriFrontendImports() == 0);
    __End(&application);
}

/** 100 frames: one for each refresh, with three buffers. No copy goes into a shown image. */
static void
__TestSoftPacing(void)
{
    struct __Application application;
    struct __SyncValues  before;
    struct __SyncValues  after;
    uint64_t             refreshes;
    uint32_t             i;

    __SoftStart(&application, "egl-soft-pacing");
    __SoftFrames(&application, 1, 3);
    for (i = 4; i < 104; i++) {
        refreshes = g_machine.Refreshes;
        before = __ReadSync(&application);
        __SoftFrames(&application, i, 1);
        after = __ReadSync(&application);
        assert(after.Sequence == before.Sequence + 1 && after.Frames == before.Frames + 1);
        assert(g_machine.Refreshes == refreshes + 1);
    }
    assert(g_machine.Fixture.Backend.CreateCalls == 3 && g_machine.Fixture.Backend.PresentCalls == 103);
    __End(&application);
}

/**
 * The driver names more or less than the window has. The copy is cut to the window, and reads
 * nothing that the call did not name (ASan).
 */
static void
__TestSoftSizes(void)
{
    static const struct {
        int32_t RowPixels, Rows;
    } sizes[] = { { 28, 0 }, { 0, 4 }, { 60, 9 }, { -30, 0 }, { 0, -5 }, { -1, -1 }, { 5, -3 } };
    struct __Application application;
    uint32_t             i;

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        __SoftStart(&application, "egl-soft-sizes");
        g_machine.RowPixels = sizes[i].RowPixels;
        g_machine.Rows = sizes[i].Rows;
        __SoftDraw(i);
        __Swap(&application);
        __ExpectFrame(i, (uint32_t)((int32_t)__SOFT_WIDTH + (sizes[i].RowPixels < 0 ? sizes[i].RowPixels : 0)),
                      (uint32_t)((int32_t)__SOFT_HEIGHT + (sizes[i].Rows < 0 ? sizes[i].Rows : 0)));
        __End(&application);
    }
}

/**
 * The calls of the loader that a swap does not make: a part of the window (putImage2), a part
 * that lies outside of it, and a read of the front buffer, which is black.
 */
static void
__TestSoftLoader(void)
{
    enum { __PARTS = 7 };
    static const struct {
        int X, Y, Width, Height, CopiedWidth, CopiedHeight;
    } parts[__PARTS] = {
        { 10, 5, 8, 3, 8, 3 }, { 96, 18, 8, 5, 4, 2 }, { 0, 0, 8, 1, 8, 1 },
        { 100, 0, 8, 1, 0, 0 }, { 0, 20, 8, 1, 0, 0 }, { -1, 2, 8, 1, 0, 0 }, { 4, -1, 8, 2, 0, 0 }
    };
    // Rows of 11 pixels, of which a part has at most 8.
    static uint32_t                   data[5U * 11U];
    static uint32_t                   expected[__SOFT_STRIDE * __SOFT_HEIGHT];
    struct __Application              application;
    const __DRIswrastLoaderExtension* loader;
    struct dri_drawable*              drawable;
    void*                             context;
    const uint32_t*                   pixels;
    uint32_t                          front[9];
    int                               sizes[4];
    uint32_t                          i;
    int                               x;
    int                               y;

    __SoftStart(&application, "egl-soft-loader");
    loader = DriFrontendSoftwareLoader(&drawable, &context);
    // drisw.c calls getImage2 from version 3 on, and may use shared memory from version 4 on.
    assert(loader->base.version == 2 && loader->putImage2 != NULL);
    loader->getDrawableInfo(drawable, &sizes[0], &sizes[1], &sizes[2], &sizes[3], context);
    assert(sizes[0] == 0 && sizes[1] == 0 && sizes[2] == (int)__SOFT_WIDTH && sizes[3] == (int)__SOFT_HEIGHT);

    // The back buffer is the second image that was made.
    pixels = MachinePixels(&g_machine.Fixture.Backend.Storages[1]);
    memset(expected, 0xCC, sizeof(expected));
    for (i = 0; i < sizeof(data) / sizeof(data[0]); i++) {
        data[i] = 0x00100000U + i;
    }
    for (i = 0; i < __PARTS; i++) {
        loader->putImage2(drawable, __DRI_SWRAST_IMAGE_OP_SWAP, parts[i].X, parts[i].Y, parts[i].Width,
                          parts[i].Height, 11 * 4, (char*)&data[0], context);
        for (y = 0; y < parts[i].CopiedHeight; y++) {
            for (x = 0; x < parts[i].CopiedWidth; x++) {
                expected[(uint32_t)(parts[i].Y + y) * __SOFT_STRIDE + (uint32_t)(parts[i].X + x)] =
                    data[y * 11 + x];
            }
        }
        assert(memcmp(pixels, expected, sizeof(expected)) == 0);
    }

    memset(front, 0xAB, sizeof(front));
    loader->getImage(drawable, 3, 2, 4, 2, (char*)&front[0], context);
    for (i = 0; i < 8U; i++) {
        assert(front[i] == 0);
    }
    assert(front[8] == 0xABABABABU);
    __End(&application);
}

/** The driver copies nothing: the swap fails, and no old picture is shown. */
static void
__TestSoftNoFrame(void)
{
    struct __Application application;
    uint32_t             presents;

    __SoftStart(&application, "egl-soft-no-frame");
    __SoftFrames(&application, 1, 3);
    __SoftDraw(4);
    presents = g_machine.Fixture.Backend.PresentCalls;
    g_driFrontendFault = DriFrontendFaultNoFrame;
    MachineTraceClear();
    __SwapFails(&application, EGL_BAD_SURFACE);
    assert(__Count(MachineTraceSoftwareSwap) == 1 && __Count(MachineTracePlainPresent) == 0);
    assert(g_machine.Fixture.Backend.PresentCalls == presents);
    __Swap(&application);
    __ExpectFrame(4, __SOFT_WIDTH, __SOFT_HEIGHT);
    __SoftFrames(&application, 5, 3);
    __End(&application);
}

/** A present that the display refuses fails the swap. The next one shows the same frame. */
static void
__TestSoftPresentFails(void)
{
    static const oserr_t answers[] = { OS_EUNKNOWN, OS_EBUSY, OS_ENOTSUPPORTED, OS_EINVALPARAMS };
    struct __Application application;
    uint32_t             warnings;
    uint32_t             i;

    __SoftStart(&application, "egl-soft-refused");
    __SoftFrames(&application, 1, 3);
    warnings = g_machine.EglWarnings;
    for (i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
        __SoftDraw(10U + i);
        g_machine.Fixture.Backend.FailPresent = answers[i];
        __SwapFails(&application, EGL_BAD_SURFACE);
        // Without another drawing.
        __Swap(&application);
        __ExpectFrame(10U + i, __SOFT_WIDTH, __SOFT_HEIGHT);
    }
    assert(g_machine.EglWarnings == warnings && g_machine.Fixture.Backend.CreateCalls <= 4);
    __SoftFrames(&application, 20, 3);
    __End(&application);
}

/**
 * The display takes a frame and does not answer in time. The image is not written again until
 * its events came. The next frame meets OS_EBUSY, waits, and is shown.
 */
static void
__TestSoftLostAnswer(void)
{
    struct __Application             application;
    const struct DisplayTestStorage* lost;
    uint32_t                         presents;

    __SoftStart(&application, "egl-soft-lost");
    __SoftFrames(&application, 1, 3);
    __SoftDraw(4);
    presents = g_machine.Fixture.Backend.PresentCalls;
    g_machine.HangAt = MachineTracePlainPresent;
    __SwapFails(&application, EGL_BAD_SURFACE);
    MachineSetDriver(MachineDisplayDriverRuns);
    DisplayMesaPumpServer(100);
    assert(g_machine.Fixture.Backend.PresentCalls == presents + 1);
    lost = __NewestShown();

    __SoftDraw(5);
    MachineTraceClear();
    __Swap(&application);
    assert(__Count(MachineTracePlainPresent) == 2 && __Count(MachineTraceSoftwareSwap) == 1);
    assert(__NewestShown() != lost);
    __ExpectFrame(5, __SOFT_WIDTH, __SOFT_HEIGHT);
    __SoftFrames(&application, 6, 20);
    __End(&application);
}

/**
 * The display releases no buffer, so the window has none for the next frame. The driver keeps
 * that frame. It is shown once a buffer is free, and the swap before fails as in the V3D mode.
 */
static void
__TestSoftNoBackBuffer(void)
{
    struct __Application              application;
    const __DRIswrastLoaderExtension* loader;
    struct dri_drawable*              drawable;
    void*                             context;
    uint32_t                          pixel = 0x00FFFFFFU;
    uint32_t                          i;

    __SoftStart(&application, "egl-soft-no-back");
    g_machine.Releases = MachineReleasesHeld;
    __SoftFrames(&application, 1, 2);
    __SoftDraw(3);
    __SwapFails(&application, EGL_BAD_SURFACE);
    __ExpectFrame(3, __SOFT_WIDTH, __SOFT_HEIGHT);
    assert(g_machine.Fixture.Backend.CreateCalls == 4 && g_machine.Fixture.Backend.PresentCalls == 3);

    // Now every image is with the display. A copy has no place to go.
    loader = DriFrontendSoftwareLoader(&drawable, &context);
    loader->putImage(drawable, __DRI_SWRAST_IMAGE_OP_SWAP, 0, 0, 1, 1, (char*)&pixel, context);
    assert(g_machine.Fixture.Backend.StorageCount == 4);
    for (i = 0; i < 4U; i++) {
        assert(MachinePixels(&g_machine.Fixture.Backend.Storages[i])[0] != pixel);
    }
    __SoftDraw(4);
    MachineTraceClear();
    __SwapFails(&application, EGL_BAD_SURFACE);
    assert(__Count(MachineTraceSoftwareSwap) == 0 && __Count(MachineTraceSpare) == 0);

    MachineSendReleases();
    __Swap(&application);
    __ExpectFrame(4, __SOFT_WIDTH, __SOFT_HEIGHT);
    assert(g_machine.Fixture.Backend.CreateCalls == 4);
    __SoftFrames(&application, 5, 5);
    __End(&application);
}

/** The scaler stops: the swap fails at its deadline, before anything is copied. */
static void
__TestSoftDeadline(void)
{
    struct __Application application;
    uint64_t             start;

    __SoftStart(&application, "egl-soft-deadline");
    __SoftFrames(&application, 1, 3);
    g_machine.Scaler = MachineScalerStopped;
    __SoftDraw(4);
    MachineTraceClear();
    start = MachineNow();
    __SwapFails(&application, EGL_BAD_SURFACE);
    assert(MachineNow() - start >= __DEADLINE_MIN_NS && MachineNow() - start <= __DEADLINE_MAX_NS);
    assert(__Count(MachineTraceSoftwareSwap) == 0 && __Count(MachineTracePlainPresent) == 0);
    g_machine.Scaler = MachineScalerRuns;
    __Swap(&application);
    __ExpectFrame(4, __SOFT_WIDTH, __SOFT_HEIGHT);
    __SoftFrames(&application, 5, 5);
    __End(&application);
}

/** A window that is made again, on the same EGL display and after a new start. */
static void
__TestSoftWindowAgain(void)
{
    struct __Application application;

    __SoftStart(&application, "egl-soft-again");
    __SoftFrames(&application, 1, 5);
    __DestroyWindow(&application);
    assert(MachineLiveImages() == 1);
    g_machine.FirstPictureBlack = 0;
    __CreateWindow(&application);
    assert(g_machine.FirstPictureBlack == 1);
    __SoftFrames(&application, 6, 5);
    __DestroyWindow(&application);
    assert(eglDestroyContext(application.Display, application.Context));
    assert(eglTerminate(application.Display));

    __Initialize(&application);
    __CreateContext(&application);
    __CreateWindow(&application);
    __SoftFrames(&application, 11, 5);
    // Each start looks for a graphics driver once.
    assert(g_machine.ScreenCreates == 2 && g_machine.SoftwareCreates == 2);
    __End(&application);
}

/** Lost windows. The reasons say nothing about a graphics driver, which there is none of. */
static void
__TestSoftLost(void)
{
    struct __Application application;
    uint32_t             warnings;
    uint32_t             i;

    // The output does not show the window any more. One such answer can be made good.
    __SoftStart(&application, "egl-soft-output");
    __SoftFrames(&application, 1, 3);
    __SoftDraw(4);
    warnings = g_machine.EglWarnings;
    for (i = 0; i < 2U; i++) {
        assert(g_machine.EglWarnings == warnings);
        g_machine.Fixture.Backend.FailPresent = OS_EINVALPARAMS;
        __SwapFails(&application, i == 0 ? EGL_BAD_SURFACE : EGL_BAD_NATIVE_WINDOW);
    }
    __ExpectLost(&application, warnings);
    assert(__CountWarning("the window is lost: the output no longer shows the window") == 1);
    assert(__CountWarning("graphics") == 0);
    __EndLost(&application);
    MachineStop();

    // The display driver ends.
    __SoftStart(&application, "egl-soft-gone");
    __SoftFrames(&application, 1, 3);
    MachineRefresh(2);
    DisplayMesaPumpServer(0);
    __SoftDraw(4);
    __Swap(&application);
    MachineRefresh(2);
    __SoftDraw(5);
    MachineSetDriver(MachineDisplayDriverGone);
    warnings = g_machine.EglWarnings;
    __SwapFails(&application, EGL_BAD_NATIVE_WINDOW);
    __ExpectLost(&application, warnings);
    assert(__CountWarning("the window is lost: the display driver is gone") == 1);
    __EndLost(&application);
    MachineStop();
}

/** A display that could wait on rendering gets the plain present too. */
static void
__TestSoftOnWaitingDisplay(void)
{
    struct __Application application;

    MachineStart("egl-soft-waiting");
    MachineChangeMode(__SOFT_WIDTH, __SOFT_HEIGHT, 60000);
    g_machine.Graphics = OS_ENOENT;
    g_machine.Software = MachineSoftwareBuilt;
    __Initialize(&application);
    assert(vali_display_can_wait_on_rendering(g_machine.Client));
    __CreateContext(&application);
    __CreateWindow(&application);
    MachineTraceClear();
    __SoftFrames(&application, 1, 10);
    assert(__Count(MachineTracePlainPresent) == 10 && __Count(MachineTracePresent) == 0);
    assert(g_machine.Fixture.Backend.AttachCalls == 0 && g_machine.Fixture.Backend.HeldCalls == 0);
    __End(&application);
}

/////////////////////////////////////////////////////////////////////////////
// The surfaceless platform.

/**
 * eglInitialize of the surfaceless platform looks for a graphics driver once, and takes the
 * software driver only when there is none.
 */
static void
__TestSurfaceless(void)
{
    static const struct {
        oserr_t  Graphics;
        uint32_t SoftwareCreates;
        bool     Starts;
    } machines[] = { { OS_EOK, 0, true }, { OS_ENOENT, 1, true }, { OS_EUNKNOWN, 1, false } };
    EGLDisplay display;
    uint32_t   i;

    display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    assert(display != EGL_NO_DISPLAY);
    for (i = 0; i < sizeof(machines) / sizeof(machines[0]); i++) {
        MachineStart("egl-surfaceless");
        g_machine.Graphics = machines[i].Graphics;
        g_machine.Software = MachineSoftwareBuilt;
        assert(eglInitialize(display, NULL, NULL) == (machines[i].Starts ? EGL_TRUE : EGL_FALSE));
        assert(g_machine.ScreenCreates == 1 && g_machine.SoftwareCreates == machines[i].SoftwareCreates);
        assert(g_machine.Fixture.Handles.Count == 0);
        if (machines[i].Starts) {
            assert(eglTerminate(display));
        }
        MachineStop();
    }
}

int
main(void)
{
    __TestInitialize();
    __TestInitializeErrors();
    __TestInitializeFails();
    __TestNativeWindow();
    __TestFirstPicture();
    __TestWindowFails();
    __TestFrameOrder();
    __TestPacing();
    __TestHeldUpSwap();
    __TestSlowRendering();
    __TestRenderPoint();
    __TestSwapWithoutDrawing();
    __TestBufferLimit();
    __TestNoBackBuffer();
    __TestSpareImage();
    __TestBufferFails();
    __TestPresentedDeadline();
    __TestRefusedFrame();
    __TestDroppedFrame();
    __LostPresentTaken(__LostFrameShownLater);
    __LostPresentTaken(__LostFrameShownBefore);
    __LostPresentTaken(__LostFrameShownMeanwhile);
    __TestLostPresentRefused();
    __TestLostFirstPicture();
    __TestWindowAgain();
    __TestSlowModeSwitch();
    __TestWindowWhileBusy();
    __TestWindowBusyTooLong();
    __TestWindowAfterNewList();
    __TestWindowInPreferredMode();
    __TestWindowWithoutMode();
    __TestLostEvents();
    __TestUnexpectedEvent();
    __TestDisplayDriverEnds();
    __TestDisplayDriverHangs();
    __TestGraphicsDriverEnds();
    __TestRenderSourceLost();
    __TestGraphicsReasons();
    __TestSwapInterval();
    __TestDestroyWindow();
    __TestTerminate();
    __TestTerminateUnshown();
    __TestTerminateCurrent();
    __TestContextHoldsBuffer();
    __TestSoftInitialize();
    __TestSoftNextToGraphics();
    __TestSoftFrame();
    __TestSoftPacing();
    __TestSoftSizes();
    __TestSoftLoader();
    __TestSoftNoFrame();
    __TestSoftPresentFails();
    __TestSoftLostAnswer();
    __TestSoftNoBackBuffer();
    __TestSoftDeadline();
    __TestSoftWindowAgain();
    __TestSoftLost();
    __TestSoftOnWaitingDisplay();
    __TestSurfaceless();
    printf("egl-window-platform: all tests passed\n");
    return 0;
}
