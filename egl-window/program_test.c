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
 * Test of the board program gleswindow (testing/target/gleswindow)
 * - The program's own steps run on Mesa's EGL with the platform vali, the real
 *   display client and the real display-common (machine.h). GLES 2 and the DRI
 *   frontend are stand-ins.
 * - A pass with both rounds, and runs in which something is wrong: each must
 *   end with one FAIL line that names the step, as the last line, and must
 *   give everything back.
 * - The refresh rate, which the program reads through a read-only session of the
 *   display service (display_host.h): modes of 60, 50 and 30 Hz, more than one mode of
 *   the window's size, and a service that does not tell it.
 * - The software renderer: 60 timed frames in each round and no upper limit for the time
 *   of a frame. The text in GL_RENDERER decides that, not the machine.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_host.h"
#include "dri_frontend.h"
#include "gl_standin.h"
#include "gleswindow.h"
#include "machine.h"
#include "window_scene.h"

#define __LINES 512U

// The smallest window that the program takes. Its pictures cost less time here than those
// of the boards.
#define __SMALL_WIDTH  GLES_WINDOW_MIN_WIDTH
#define __SMALL_HEIGHT GLES_WINDOW_MIN_HEIGHT

// The pictures shown with apply_state in the last run.
static uint32_t g_passApplies;

static char     g_lines[__LINES][GLES_WINDOW_LINE_BYTES + 2U];
static uint32_t g_lineCount;

void
GlesWindowLog(
    _In_ enum GlesWindowLevel level,
    _In_ const char*          format,
    ...)
{
    va_list arguments;
    int     length;

    (void)level;
    assert(g_lineCount < __LINES);
    va_start(arguments, format);
    length = vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    // The Vali log cuts a longer line.
    assert(length > 0 && length <= (int)GLES_WINDOW_LINE_BYTES);
    assert(strncmp(g_lines[g_lineCount], GLES_WINDOW_PREFIX ": ", strlen(GLES_WINDOW_PREFIX) + 2U) == 0);
    if (getenv("EGL_WINDOW_LINES") != NULL) {
        printf("%s\n", g_lines[g_lineCount]);
    }
    g_lineCount++;
}

/** The clock of the machine, so a wait for a driver takes no time here. */
uint64_t
GlesWindowNowMs(void)
{
    return MachineNow() / 1000000U;
}

static uint32_t
__CountLines(
    _In_ const char* text)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < g_lineCount; i++) {
        count += strstr(g_lines[i], text) != NULL;
    }
    return count;
}

/** Starts a machine and the program's own connection to its display service. */
static void
__StartMachine(
    _In_ const char* suite)
{
    MachineStart(suite);
    DisplayHostStart();
}

/**
 * Runs the program and compares its last line. Nothing may be left, and only
 * the last line may be a summary.
 */
static void
__Run(
    _In_ const char* name,
    _In_ const char* summary)
{
    struct GlesWindowResult result;
    uint32_t                i;

    g_lineCount = 0;
    GlStandinReset();
    GlesWindowRun(&result);
    if (strncmp(g_lines[g_lineCount - 1U], summary, strlen(summary)) != 0) {
        fprintf(stderr, "%s: the last line is \"%s\", expected \"%s\"\n", name, g_lines[g_lineCount - 1U], summary);
        abort();
    }
    assert(__CountLines("gles-window: PASS") + __CountLines("gles-window: FAIL") == 1);
    assert((result.Verdict == GlesWindowPassed) == (strcmp(summary, "gles-window: PASS") == 0));
    assert(g_machine.WrongDraws == 0 && g_machine.ClientWaits == 0);
    g_passApplies = 0;
    for (i = 0; i < g_machine.TraceLength; i++) {
        g_passApplies += g_machine.Trace[i] == MachineTraceApply;
    }
    // Each round asks once for the refresh rate, after its window exists.
    assert(g_displayHost.Reads == __CountLines(": create-window: ok, "));
    assert(__CountLines(": refresh-rate: ") == g_displayHost.Reads);
    DisplayHostStop();
    MachineStop();
    printf("%s: %s\n", name, g_lines[g_lineCount - 1U]);
}

static void
__TestPass(void)
{
    __StartMachine("program-pass");
    g_glFault = GlFaultNone;
    __Run("pass", "gles-window: PASS");
    // 600 and 300 timed frames, ten in a line. The last frame of a step is on
    // the screen only after its last swap.
    assert(__CountLines(", sequence ") == 60U + 30U + 2U);
    assert(__CountLines("round 2: frames ") == 30U);
    assert(__CountLines("round 1: timed-frames: ok, 599 frames") == 1);
    assert(__CountLines(" 0 of them late") == 2);
    assert(__CountLines(": refresh-rate: ok, mode 0 is 1920x1080 at 60000 mHz") == 2);
    assert(__CountLines("round 1: new-window: ok, made again after ") == 1);
    assert(__CountLines("round 2: terminate-current: ok, the display closed after ") == 1);
    assert(__CountLines("round 2: start-again: ok, a new window after ") == 1);
    assert(__CountLines("release: done") == 2);
    // Two windows in each round, and each one begins with a black picture.
    assert(g_passApplies == 4);
}

/** What a wrong picture looks like in the log. */
static void
__TestPictures(void)
{
    static const struct {
        enum GlFault Fault;
        const char*  Name;
        const char*  Summary;
    } cases[] = {
        { GlFaultUpsideDown, "upside down",
          "gles-window: FAIL at round 1 check-frames: frame 0: the top left square at (64,64) is 0x0000ff, "
          "expected 0xff0000" },
        { GlFaultSwapped, "red and blue swapped",
          "gles-window: FAIL at round 1 check-frames: frame 0: the top left square at (64,64) is 0x0000ff" },
        { GlFaultLastRows, "last rows missing",
          "gles-window: FAIL at round 1 check-frames: frame 0: the bottom left pixel at (0,1079) is " },
        { GlFaultStill, "triangle does not move",
          "gles-window: FAIL at round 1 check-frames: frame 3: the triangle base, right at " },
        { GlFaultReadNothing, "nothing read",
          "gles-window: FAIL at round 1 check-frames: frame 0: the top left square at (64,64) is 0xa5a5a5" },
        { GlFaultCompile, "shader",
          "gles-window: FAIL at round 1 build-scene: the vertex shader did not compile: 0:1: a made up error" },
        { GlFaultDraw, "draw error",
          "gles-window: FAIL at round 1 check-frames: drawing left GL error 0x0502" }
    };
    uint32_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __StartMachine("program-picture");
        g_glFault = cases[i].Fault;
        __Run(cases[i].Name, cases[i].Summary);
    }
    g_glFault = GlFaultNone;
}

/** A machine without the drivers, as every QEMU machine is. */
static void
__TestNoDrivers(void)
{
    __StartMachine("program-no-gpu");
    g_machine.Graphics = OS_ENOENT;
    __Run("no graphics driver", "gles-window: FAIL at round 1 initialize: eglInitialize failed after ");
    assert(__CountLines("trying again") == 7 && g_machine.ScreenCreates == 8);

    __StartMachine("program-no-display");
    g_machine.DisplayDriver = OS_ENOENT;
    __Run("no display driver", "gles-window: FAIL at round 1 initialize: eglInitialize failed after ");

    __StartMachine("program-no-window");
    g_machine.AttachStatus = OS_ETIMEOUT;
    __Run("no window", "gles-window: FAIL at round 1 create-window: eglCreateWindowSurface(window 1) failed, "
                       "EGL error 0x3003 (EGL_BAD_ALLOC)");
}

/**
 * The Raspberry Pi 4 run of 2026-12-22: the system was busy, and the program was
 * held up inside eglSwapBuffers, after it gave its frame to the display. The
 * display took the frame meanwhile, and the same swap read that event when it
 * looked for the next buffer. The next swap has nothing to wait for and sees no
 * new frame. That is no fault.
 */
static void
__TestHeldUp(void)
{
    uint32_t refreshes;

    // From one refresh, which is not always enough, to four, which is as long
    // as the longest frame of that run.
    for (refreshes = 1; refreshes <= 4; refreshes++) {
        __StartMachine("program-held-up");
        g_machine.StallEvery = 13;
        g_machine.StallRefreshes = refreshes;
        __Run("held up", "gles-window: PASS");
        assert(__CountLines("round 1: timed-frames: ok, 599 frames") +
               __CountLines("round 1: timed-frames: ok, 600 frames") == 1);
        assert(__CountLines("round 1: frames 8-17, sequence 10-19, ms ") == 1);
        assert(__CountLines("round 1: frames 588-597, sequence 590-599, ms ") == 1);
    }
}

/** The display drops a frame, so a swap returns while its count lags behind. */
static void
__TestFrameLost(void)
{
    __StartMachine("program-frame-lost");
    // The jobs still run when the display gets a frame, so it holds each one.
    g_machine.JobRefreshes = 3;
    g_machine.DropAt = 40;
    __Run("frame lost", "gles-window: FAIL at round 1 timed-frames: frame 40: the display took 39 frames, "
                        "expected 40 or 41");
}

/** A GPU that needs three refreshes for each frame misses most of them. */
static void
__TestSlow(void)
{
    __StartMachine("program-slow");
    g_machine.JobRefreshes = 3;
    __Run("slow", "gles-window: FAIL at round 1 timed-frames: a frame took ");
}

/**
 * The frames of a display with another refresh rate. The program draws for the same
 * time, no frame is late, and the limits of the mean time have moved with the rate.
 */
static void
__TestRefreshRates(void)
{
    static const struct {
        uint32_t    Rate;
        const char* Mode;
        const char* FirstRound;
        const char* SecondRound;
        const char* NewWindow;
        const char* Slow;
    } rates[] = {
        { 60000U, "ok, mode 0 is 640x480 at 60000 mHz", "ok, 599 frames, 16666 us", "ok, 299 frames, 16666 us",
          "68 frames shown", "expected 16000 to 25000 us at 60000 mHz" },
        { 50000U, "ok, mode 0 is 640x480 at 50000 mHz", "ok, 499 frames, 20000 us", "ok, 249 frames, 20000 us",
          "58 frames shown", "expected 19200 to 30000 us at 50000 mHz" },
        { 30000U, "ok, mode 0 is 640x480 at 30000 mHz", "ok, 299 frames, 33333 us", "ok, 149 frames, 33333 us",
          "38 frames shown", "expected 31999 to 49999 us at 30000 mHz" }
    };
    uint32_t i;

    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        __StartMachine("program-rate");
        MachineChangeMode(__SMALL_WIDTH, __SMALL_HEIGHT, rates[i].Rate);
        __Run("refresh rate", "gles-window: PASS");
        assert(__CountLines(rates[i].Mode) == 2 && __CountLines(" 0 of them late") == 2);
        assert(__CountLines(rates[i].FirstRound) == 1 && __CountLines(rates[i].SecondRound) == 1);
        assert(__CountLines(rates[i].NewWindow) == 1);

        // Every frame misses a refresh or two.
        __StartMachine("program-rate-slow");
        MachineChangeMode(__SMALL_WIDTH, __SMALL_HEIGHT, rates[i].Rate);
        g_machine.JobRefreshes = 3;
        __Run("slow at another rate", "gles-window: FAIL at round 1 timed-frames: a frame took ");
        assert(__CountLines(rates[i].Slow) == 2);
    }
}

/** Gives output 0 two modes, and marks one of them as preferred, or none. */
static void
__TwoModes(
    _In_ struct DisplayMode first,
    _In_ struct DisplayMode second,
    _In_ uint32_t           preferred)
{
    struct DisplayMode* modes = g_machine.Fixture.Backend.Modes[0];

    modes[0] = first;
    modes[1] = second;
    if (preferred < 2U) {
        modes[preferred].Flags = DISPLAY_MODE_PREFERRED;
    }
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 2;
    g_machine.Fixture.Backend.Outputs[0].ListNumber++;
}

/**
 * Two modes have the size of the window. The EGL platform gives the window the one that
 * the monitor prefers, and mode 0 when it prefers none. The program must judge the window
 * by the same mode.
 */
static void
__TestTwoModesOfOneSize(void)
{
    static const struct DisplayMode slow = { .Width = __SMALL_WIDTH, .Height = __SMALL_HEIGHT, .RefreshRate = 50000U };
    static const struct DisplayMode fast = { .Width = __SMALL_WIDTH, .Height = __SMALL_HEIGHT, .RefreshRate = 60000U };
    uint32_t                        preferred;

    for (preferred = 0; preferred <= 2U; preferred++) {
        __StartMachine("program-two-modes");
        __TwoModes(slow, fast, preferred);
        __Run("two modes of one size", "gles-window: PASS");
        assert(__CountLines(preferred == 1U ? "refresh-rate: ok, mode 1 is 640x480 at 60000 mHz"
                                            : "refresh-rate: ok, mode 0 is 640x480 at 50000 mHz") == 2);
        assert(__CountLines(" 0 of them late") == 2);
    }
}

/** A machine in the small mode at 60 Hz. */
static void
__StartSmallMachine(
    _In_ const char* suite)
{
    __StartMachine(suite);
    MachineChangeMode(__SMALL_WIDTH, __SMALL_HEIGHT, 60000U);
}

#define __LLVMPIPE "llvmpipe (LLVM 23.1.1, 128 bits)"

/** A machine without a V3D, whose display copies the pictures. The platform draws in software. */
static void
__StartSoftwareMachine(
    _In_ const char* suite)
{
    MachineStartCopying(suite);
    DisplayHostStart();
    MachineChangeMode(__SMALL_WIDTH, __SMALL_HEIGHT, 60000U);
    g_machine.Graphics = OS_ENOENT;
    g_machine.Software = MachineSoftwareBuilt;
}

/** The lines that a pass with the software renderer has. The rest is as with the V3D. */
static void
__ExpectSoftwareRounds(void)
{
    // The last frame of a step is on the screen only after its last swap.
    assert(__CountLines("round 1: timed-frames: ok, 59 frames") == 1);
    assert(__CountLines("round 2: timed-frames: ok, 59 frames") == 1);
    assert(__CountLines("round 1: frames ") == 6U && __CountLines("round 2: frames ") == 6U);
    assert(__CountLines("round 1: new-window: ok, made again after ") == 1);
    assert(__CountLines("round 2: start-again: ok, a new window after ") == 1);
}

static void
__TestSoftwareRenderer(void)
{
    g_glRenderer = __LLVMPIPE;
    __StartSoftwareMachine("program-software");
    __Run("software", "gles-window: PASS");
    __ExpectSoftwareRounds();
    assert(__CountLines(": renderer: ok, " __LLVMPIPE ", ") == 2 && __CountLines(" 0 of them late") == 2);
    // One search for a V3D in each start: two rounds, and the start-again step.
    assert(g_machine.ScreenCreates == 3 && g_machine.SoftwareCreates == 3);

    // Every frame takes three refreshes and more, and is only counted as late. The text of the
    // renderer decides, so a V3D that names itself like this gets the same rule.
    __StartSmallMachine("program-software-slow");
    g_machine.JobRefreshes = 3;
    __Run("slow software", "gles-window: PASS");
    __ExpectSoftwareRounds();
    assert(__CountLines(" 0 of them late") == 0);

    // The same software machine with another name is judged as a V3D.
    g_glRenderer = "V3D 7.1.7.0";
    __StartSoftwareMachine("program-software-unnamed");
    __Run("software with the name of a V3D", "gles-window: PASS");
    assert(__CountLines("round 1: timed-frames: ok, 599 frames") == 1);
    assert(__CountLines("round 2: timed-frames: ok, 299 frames") == 1);
    g_glRenderer = "stand-in";
}

static struct DisplayMode g_savedModes[DISPLAY_TEST_MODES];
static uint32_t           g_savedCount;

/** Another monitor is there while the program asks, so the list differs from the window's. */
static void
__OtherMonitor(void)
{
    static const struct DisplayMode other = { .Width = 800U, .Height = 600U, .RefreshRate = 75000U };
    static const struct DisplayMode wanted = {
        .Width = __SMALL_WIDTH, .Height = __SMALL_HEIGHT, .RefreshRate = 60000U
    };

    memcpy(g_savedModes, g_machine.Fixture.Backend.Modes[0], sizeof(g_savedModes));
    g_savedCount = g_machine.Fixture.Backend.Outputs[0].ModeCount;
    __TwoModes(other, wanted, 0);
}

static void
__OtherMonitorWithoutMode(void)
{
    static const struct DisplayMode sameHeight = { .Width = 800U, .Height = __SMALL_HEIGHT, .RefreshRate = 75000U };
    static const struct DisplayMode sameWidth = { .Width = __SMALL_WIDTH, .Height = 600U, .RefreshRate = 75000U };

    __OtherMonitor();
    __TwoModes(sameHeight, sameWidth, 0);
}

static void
__FirstMonitor(void)
{
    memcpy(g_machine.Fixture.Backend.Modes[0], g_savedModes, sizeof(g_savedModes));
    g_machine.Fixture.Backend.Outputs[0].ModeCount = g_savedCount;
}

/** Mode 0 has another size by now. The mode of the window's size counts. */
static void
__TestModeAtOtherIndex(void)
{
    __StartSmallMachine("program-other-index");
    g_displayHost.Change = __OtherMonitor;
    g_displayHost.Restore = __FirstMonitor;
    __Run("mode at another index", "gles-window: PASS");
    assert(__CountLines("refresh-rate: ok, mode 1 is 640x480 at 60000 mHz") == 2);
}

/** The service names a slower mode than the display has, so the frames come too fast. */
static void
__SlowerModeNamed(void)
{
    static const struct DisplayMode slower = {
        .Width = __SMALL_WIDTH, .Height = __SMALL_HEIGHT, .RefreshRate = 50000U
    };

    __OtherMonitor();
    __TwoModes(slower, slower, 0);
}

/** Frames that the display does not pace fail with each renderer. */
static void
__TestTooFast(void)
{
    __StartSmallMachine("program-fast");
    g_displayHost.Change = __SlowerModeNamed;
    g_displayHost.Restore = __FirstMonitor;
    __Run("too fast", "gles-window: FAIL at round 1 timed-frames: a frame took 16666 us on average, "
                      "expected 19200 to 30000 us at 50000 mHz");

    g_glRenderer = __LLVMPIPE;
    __StartSoftwareMachine("program-software-fast");
    g_displayHost.Change = __SlowerModeNamed;
    g_displayHost.Restore = __FirstMonitor;
    __Run("software too fast", "gles-window: FAIL at round 1 timed-frames: a frame took 16666 us on average, "
                               "expected at least 19200 us at 50000 mHz");
    g_glRenderer = "stand-in";
}

static void
__FailOutput(void)
{
    g_machine.Fixture.Backend.FailDescribe = OS_EDEVFAULT;
}

// The service has room for three sessions. One is that of EGL.
#define __OTHER_SESSIONS (DISPLAY_TEST_SESSIONS - 1U)

static struct DisplayTestPeer       g_others[__OTHER_SESSIONS];
static struct ctt_displaysessionref g_otherSessions[__OTHER_SESSIONS];

/** Other clients take every session that is left, so the service refuses an open. */
static void
__FillSessions(void)
{
    uint32_t i;

    for (i = 0; i < __OTHER_SESSIONS; i++) {
        DisplayTestConnect(&g_machine.Fixture, &g_others[i]);
        assert(DisplayTestOpen(&g_machine.Fixture, &g_others[i], DISPLAY_COMMON_VERSION, 0, &g_otherSessions[i]) ==
               OS_EOK);
    }
}

static void
__EmptySessions(void)
{
    uint32_t i;

    for (i = 0; i < __OTHER_SESSIONS; i++) {
        assert(DisplayTestClose(&g_machine.Fixture, &g_others[i], &g_otherSessions[i]) == OS_EOK);
        DisplayTestDisconnect(&g_machine.Fixture, &g_others[i]);
    }
}

/**
 * The program cannot learn the rate. It writes one warning in each round that names the
 * step, goes on with 60 Hz and passes on a display of 60 Hz.
 */
static void
__TestRateNotKnown(void)
{
    __StartSmallMachine("program-no-mode");
    g_displayHost.Change = __OtherMonitorWithoutMode;
    g_displayHost.Restore = __FirstMonitor;
    __Run("no mode of the size", "gles-window: PASS");
    assert(__CountLines("refresh-rate: not known, looking for a mode of the window's size failed: ") == 2);
    assert(__CountLines("going on with 60000 mHz") == 2);

    __StartSmallMachine("program-no-service");
    g_displayHost.FindStatus = OS_ETIMEOUT;
    __Run("no display service", "gles-window: PASS");
    assert(__CountLines("refresh-rate: not known, looking for the display driver failed: ") == 2);

    __StartSmallMachine("program-output-fails");
    g_displayHost.Change = __FailOutput;
    __Run("output cannot be read", "gles-window: PASS");
    assert(__CountLines("refresh-rate: not known, get_output failed: ") == 2);

    __StartSmallMachine("program-refused");
    g_displayHost.Change = __FillSessions;
    g_displayHost.Restore = __EmptySessions;
    __Run("open refused", "gles-window: PASS");
    assert(__CountLines("refresh-rate: not known, open of a read-only session failed: ") == 2);
}

int
main(void)
{
    __TestPass();
    __TestPictures();
    __TestNoDrivers();
    __TestSlow();
    __TestFrameLost();
    __TestRefreshRates();
    __TestTwoModesOfOneSize();
    __TestModeAtOtherIndex();
    __TestRateNotKnown();
    __TestSoftwareRenderer();
    __TestTooFast();
    __TestHeldUp();
    printf("egl-window-program: all tests passed\n");
    return 0;
}
