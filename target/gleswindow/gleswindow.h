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
 * GLES window test: what the test steps share with the entry files.
 *
 * The test (gleswindow.c) only calls EGL, GLES 2 and the functions below.
 * Each platform has one entry file that starts the test and supplies the two
 * functions every platform does differently:
 * - main_vali.c: a Vali service. Lines go to the system log.
 * - main_host.c: a Linux program for the host tests. Lines go to stdout.
 * GlesWindowReadMode comes from display_mode.c on Vali. main_host.c has its own, as a
 * Linux program has no display service.
 *
 * Every line the test writes starts with GLES_WINDOW_PREFIX and is at most
 * GLES_WINDOW_LINE_BYTES long, the most the Vali system log keeps of one
 * message (OSKERNELLOG_MESSAGE_MAX).
 */

#ifndef __GLES_WINDOW_H__
#define __GLES_WINDOW_H__

#include <os/osdefs.h>
#include <stdint.h>

#define GLES_WINDOW_PREFIX     "gles-window"
#define GLES_WINDOW_LINE_BYTES 255U

// Longest reason of a failure. A summary line adds the prefix, " FAIL at ",
// the round and step and ": " in front of it, which stays below
// GLES_WINDOW_LINE_BYTES.
#define GLES_WINDOW_REASON_BYTES 180U

/** How important a line is. A Vali line goes to the system log at this level. */
enum GlesWindowLevel {
    GlesWindowNotice,
    GlesWindowWarning,
    GlesWindowError
};

/** Where the test stands. */
enum GlesWindowVerdict {
    GlesWindowRunning,
    GlesWindowPassed,
    GlesWindowFailed
};

/**
 * @brief The result of the test.
 * Verdict: Running until the last step decided it.
 * Round, Step: The round and the name of the first step that failed. Step is
 *              NULL unless Verdict is GlesWindowFailed.
 * Reason: Why that step failed, terminated.
 */
struct GlesWindowResult {
    enum GlesWindowVerdict Verdict;
    uint32_t               Round;
    const char*            Step;
    char                   Reason[GLES_WINDOW_REASON_BYTES];
};

/**
 * @brief Writes one line of the test. Supplied by the entry file.
 * A line longer than GLES_WINDOW_LINE_BYTES is cut there.
 *
 * @param level How important the line is.
 * @param format printf format of the whole line, without a line break.
 */
__EXTERN void
GlesWindowLog(
    _In_ enum GlesWindowLevel level,
    _In_ const char*          format,
    ...);

/**
 * @brief Reads a clock that only moves forward. Supplied by the entry file.
 * @return Milliseconds since some fixed point. 0 when the clock cannot be read.
 */
__EXTERN uint64_t
GlesWindowNowMs(void);

/**
 * @brief The mode of the window.
 * Index: Its index in the list of modes of output 0.
 * RefreshMillihertz: The refresh rate, never 0. 60 Hz is 60000.
 */
struct GlesWindowMode {
    uint32_t Index;
    uint32_t RefreshMillihertz;
};

/**
 * @brief Asks the display service for the mode of a window.
 *
 * @param width Width of the window in pixels.
 * @param height Height of the window in pixels.
 * @param modeOut Receives the mode.
 * @param stepOut Receives the name of the step that failed. Only valid on a failure.
 * @return OS_EOK, OS_ENOENT when no mode has the size, or the status of the step that
 *         failed. The caller logs it.
 */
__EXTERN oserr_t
GlesWindowReadMode(
    _In_  uint32_t               width,
    _In_  uint32_t               height,
    _Out_ struct GlesWindowMode* modeOut,
    _Out_ const char**           stepOut);

/**
 * @brief Runs the whole test and writes its lines. The last line is
 * "gles-window: PASS" or "gles-window: FAIL at round <n> <step>: <reason>".
 * Must run on a thread with a large stack (see main_vali.c).
 *
 * @param result Receives the result.
 */
__EXTERN void
GlesWindowRun(
    _Out_ struct GlesWindowResult* result);

#endif //!__GLES_WINDOW_H__
