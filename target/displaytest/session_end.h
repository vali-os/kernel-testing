/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * Display board test, the session-end mode (E5 of
 * docs/display-session-end-design.md).
 *
 * The program starts a second process of itself, the child. The child opens
 * the control session, imports its session handle, shows a picture and ends
 * without close. The program waits for processd's child_exited event, and
 * then must get the control session itself and show its own picture. It
 * runs two cases, one after the other: the child ends with exit(0), and the
 * child ends with abort(), which the C library reports to processd as a
 * crash. Between them the program closes its session and its handle.
 *
 * This file holds the steps of both processes. displaytest.c gives them
 * their calls on Vali, and the host test testing/graphics/
 * displaytest_session_end_test.c gives them stand-ins. Every line the
 * program logs here starts with "displaytest:", every line of the child
 * with "displaytest-child:".
 */

#ifndef __DISPLAYTEST_SESSION_END_H__
#define __DISPLAYTEST_SESSION_END_H__

#include <os/osdefs.h>

// How long the program waits for the child_exited event of a child. The
// child waits up to 10 seconds for deviced and 10 for the display device,
// and 5 for its picture.
#define DISPLAY_SESSION_END_CHILD_WAIT_NS (UINT64_C(40) * 1000000000U)

// How long the program tries to open the control session after the
// child_exited event. processd closes the child's handles right after it
// sent the event, and the display module ends the session when its cleanup
// job runs next.
#define DISPLAY_SESSION_END_OPEN_WAIT_NS (UINT64_C(3) * 1000000000U)

// The pause between two tries of open while the child's session lives.
#define DISPLAY_SESSION_END_OPEN_PAUSE_NS (UINT64_C(20) * 1000000U)

// The pictures as XRGB8888 colours: the child of the exit case shows blue,
// the child of the crash case magenta, and the program green after each.
#define DISPLAY_SESSION_END_EXIT_CHILD_COLOR  0x000000FFU
#define DISPLAY_SESSION_END_CRASH_CHILD_COLOR 0x00FF00FFU
#define DISPLAY_SESSION_END_PARENT_COLOR      0x0000FF00U

// The API path of the child's service runtime, followed by the name of its
// case. The program has its own, and each child gets another, so no child
// needs the path of one whose handles the kernel may not have closed yet.
#define DISPLAY_SESSION_END_CHILD_API_PATH "/service/displaytest-child-"

// The option on the command line of the child that names its case.
#define DISPLAY_SESSION_END_CHILD_OPTION "--session-end-child"

/** The two ways the child ends, in the order the program runs them. */
enum DisplaySessionEndCase {
    DisplaySessionEndExit = 0,
    DisplaySessionEndCrash,
    DisplaySessionEndCases
};

/**
 * How processd reported the end of the child (child_exited).
 * Exited: The child reported its exit code and no crash report came.
 * Crashed: The child sent a crash report before it ended.
 */
enum DisplaySessionEndEnding {
    DisplaySessionEndExited = 0,
    DisplaySessionEndCrashed
};

/**
 * The child_exited event of one child.
 * ExitCode: The first exit code the child reported.
 */
struct DisplaySessionEndReport {
    int                          ExitCode;
    enum DisplaySessionEndEnding Ending;
};

/**
 * The calls of both processes. displaytest.c gives the Vali ones, which log
 * their own failures.
 * SpawnChild: Starts a child of the case with display-control and asks
 *             processd for its child_exited event. childOut receives the
 *             process handle the spawn answered with.
 * WaitChildExit: Waits for the child_exited event of child until deadline
 *                (monotonic, nanoseconds). OS_ETIMEOUT when none came.
 * OpenControl: Opens a control session of the newest contract version and
 *              imports its session handle. Answers with the status of open,
 *              OS_EBUSY while another session has control.
 * ShowColor: Creates an image, paints it in color, shows it on output 0 with
 *            apply_state and waits for its presented event.
 * CloseControl: Closes the control session, then closes its handle.
 * EndProcess: Ends the child: with exit(exitCode) for Exited, with abort()
 *             for Crashed. Never returns on Vali.
 * Now: The monotonic time in nanoseconds.
 * Sleep: Waits for a number of nanoseconds.
 */
struct DisplaySessionEndCalls {
    void* Context;
    oserr_t (*SpawnChild)(
        _In_  void*                      context,
        _In_  enum DisplaySessionEndCase which,
        _Out_ uuid_t*                    childOut);
    oserr_t (*WaitChildExit)(
        _In_  void*                           context,
        _In_  uuid_t                          child,
        _In_  uint64_t                        deadline,
        _Out_ struct DisplaySessionEndReport* reportOut);
    oserr_t (*OpenControl)(
        _In_ void* context);
    oserr_t (*ShowColor)(
        _In_ void*    context,
        _In_ uint32_t color);
    oserr_t (*CloseControl)(
        _In_ void* context);
    void (*EndProcess)(
        _In_ void*                        context,
        _In_ enum DisplaySessionEndEnding how,
        _In_ int                          exitCode);
    uint64_t (*Now)(
        _In_ void* context);
    void (*Sleep)(
        _In_ void*    context,
        _In_ uint64_t nanoseconds);
};

/**
 * @brief The name of a case in the log lines: "exit" or "crash".
 */
const char*
DisplaySessionEndCaseName(
    _In_ enum DisplaySessionEndCase which);

/**
 * @brief The case with this name.
 * @param name The name, which need not end with a zero.
 * @param length Its length in bytes.
 * @return OS_EOK, or OS_EINVALPARAMS for an unknown name.
 */
oserr_t
DisplaySessionEndCaseFromName(
    _In_  const char*                 name,
    _In_  size_t                      length,
    _Out_ enum DisplaySessionEndCase* whichOut);

/**
 * @brief Checks that the child of a case ended the way the case asks, and
 * logs how it ended. A child that failed before its end exits with 1 and no
 * crash report. The graphics-end mode uses it too.
 * @param mode The name of the mode in the log lines.
 * @return OS_EOK, or OS_EUNKNOWN (logged as a FAIL line).
 */
oserr_t
DisplaySessionEndCheckReport(
    _In_ const char*                           mode,
    _In_ enum DisplaySessionEndCase            which,
    _In_ const struct DisplaySessionEndReport* report);

/**
 * @brief Writes the command line of the child of a case: the API path its
 * service runtime needs, which ends with the name of the case, and the
 * option that names its case.
 * @return OS_EOK, or OS_EBUFFER when length is too small.
 */
oserr_t
DisplaySessionEndChildArguments(
    _In_  enum DisplaySessionEndCase which,
    _Out_ char*                      buffer,
    _In_  size_t                     length);

/**
 * @brief Reads the case of the child from the command line.
 * @return OS_EOK for a child, OS_ENOENT for a command line without the
 *         option (the program itself), or OS_EINVALPARAMS for an option
 *         with an unknown case.
 */
oserr_t
DisplaySessionEndChildCase(
    _In_  const char*                 commandLine,
    _Out_ enum DisplaySessionEndCase* whichOut);

/**
 * @brief The program's part: both cases, one after the other. Logs one
 * line for each step, and a PASS line or a FAIL line at the end. Each wait
 * has a time limit.
 * @return OS_EOK when both cases passed, otherwise the first failure.
 */
oserr_t
DisplaySessionEndRun(
    _In_ const struct DisplaySessionEndCalls* calls);

/**
 * @brief The child's part: opens the control session, shows the picture of
 * its case and ends without close, by exit(0) or by abort(). A child that
 * fails before that ends with exit(1), which the program sees as a failed
 * case.
 */
void
DisplaySessionEndChildRun(
    _In_ const struct DisplaySessionEndCalls* calls,
    _In_ enum DisplaySessionEndCase           which);

#endif //!__DISPLAYTEST_SESSION_END_H__
