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
 */

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dri_frontend.h"
#include "gl_standin.h"
#include "gleswindow.h"
#include "machine.h"

#define __LINES 512U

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
    MachineStop();
    printf("%s: %s\n", name, g_lines[g_lineCount - 1U]);
}

static void
__TestPass(void)
{
    MachineStart("program-pass");
    g_glFault = GlFaultNone;
    __Run("pass", "gles-window: PASS");
    // 600 and 300 timed frames, ten in a line. The last frame of a step is on
    // the screen only after its last swap.
    assert(__CountLines(", sequence ") == 60U + 30U + 2U);
    assert(__CountLines("round 2: frames ") == 30U);
    assert(__CountLines("round 1: timed-frames: ok, 599 frames") == 1);
    assert(__CountLines(" 0 of them late") == 2);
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
        MachineStart("program-picture");
        g_glFault = cases[i].Fault;
        __Run(cases[i].Name, cases[i].Summary);
    }
    g_glFault = GlFaultNone;
}

/** A machine without the drivers, as every QEMU machine is. */
static void
__TestNoDrivers(void)
{
    MachineStart("program-no-gpu");
    g_machine.Graphics = OS_ENOENT;
    __Run("no graphics driver", "gles-window: FAIL at round 1 initialize: eglInitialize failed after ");
    assert(__CountLines("trying again") == 7 && g_machine.ScreenCreates == 8);

    MachineStart("program-no-display");
    g_machine.DisplayDriver = OS_ENOENT;
    __Run("no display driver", "gles-window: FAIL at round 1 initialize: eglInitialize failed after ");

    MachineStart("program-no-window");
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
        MachineStart("program-held-up");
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
    MachineStart("program-frame-lost");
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
    MachineStart("program-slow");
    g_machine.JobRefreshes = 3;
    __Run("slow", "gles-window: FAIL at round 1 timed-frames: a frame took ");
}

int
main(void)
{
    __TestPass();
    __TestPictures();
    __TestNoDrivers();
    __TestSlow();
    __TestHeldUp();
    __TestFrameLost();
    printf("egl-window-program: all tests passed\n");
    return 0;
}
