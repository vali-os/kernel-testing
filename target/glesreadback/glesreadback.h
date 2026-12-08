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
 * GLES read-back test: what the test steps share with the two entry files.
 *
 * The test (glesreadback.c) only calls EGL, GLES 2 and the functions below.
 * Each platform has one entry file that starts the test and supplies the
 * two functions every platform does differently:
 * - main_vali.c: a Vali service. Lines go to the system log.
 * - main_host.c: a Linux program for the host test. Lines go to stdout.
 *
 * Every line the test writes starts with GLES_READBACK_PREFIX and is at most
 * GLES_READBACK_LINE_BYTES long, the most the Vali system log keeps of one
 * message (OSKERNELLOG_MESSAGE_MAX).
 */

#ifndef __GLES_READBACK_H__
#define __GLES_READBACK_H__

#include <os/osdefs.h>
#include <stdint.h>

#define GLES_READBACK_PREFIX     "gles-readback"
#define GLES_READBACK_LINE_BYTES 255U

// Longest reason of a failure. A summary line adds the prefix, " FAIL at ",
// the step name and ": " in front of it, which stays below
// GLES_READBACK_LINE_BYTES.
#define GLES_READBACK_REASON_BYTES 192U

/** How important a line is. A Vali line goes to the system log at this level. */
enum GlesReadbackLevel {
    GlesReadbackNotice,
    GlesReadbackWarning,
    GlesReadbackError
};

/** Where the test stands. */
enum GlesReadbackVerdict {
    GlesReadbackRunning,
    GlesReadbackPassed,
    GlesReadbackFailed
};

/**
 * @brief The result of the test.
 * Verdict: Running until the last step decided it.
 * Step: The name of the first step that failed. NULL unless Verdict is
 *       GlesReadbackFailed.
 * Reason: Why that step failed, terminated.
 */
struct GlesReadbackResult {
    enum GlesReadbackVerdict Verdict;
    const char*              Step;
    char                     Reason[GLES_READBACK_REASON_BYTES];
};

/**
 * @brief Writes one line of the test. Supplied by the entry file.
 * A line longer than GLES_READBACK_LINE_BYTES is cut there.
 *
 * @param level How important the line is.
 * @param format printf format of the whole line, without a line break.
 */
__EXTERN void
GlesReadbackLog(
    _In_ enum GlesReadbackLevel level,
    _In_ const char*            format,
    ...);

/**
 * @brief Reads a clock that only moves forward. Supplied by the entry file.
 * @return Milliseconds since some fixed point. 0 when the clock cannot be read.
 */
__EXTERN uint64_t
GlesReadbackNowMs(void);

/**
 * @brief Records a failed step and logs it as an error line. Only the first
 * failure is kept for the summary. Later ones are still logged.
 *
 * @param result The result to update.
 * @param step The name of the step that failed.
 * @param format printf format of the reason.
 */
__EXTERN void
GlesReadbackFail(
    _InOut_ struct GlesReadbackResult* result,
    _In_    const char*                step,
    _In_    const char*                format,
    ...);

/**
 * @brief Runs the whole test and writes its lines. The last line is
 * "gles-readback: PASS" or "gles-readback: FAIL at <step>: <reason>".
 * Must run on a thread with a large stack (see main_vali.c).
 *
 * @param result Receives the result.
 */
__EXTERN void
GlesReadbackRun(
    _Out_ struct GlesReadbackResult* result);

#endif //!__GLES_READBACK_H__
