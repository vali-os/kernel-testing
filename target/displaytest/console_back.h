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
 * Display board test, the console-back mode (stage 7c of docs/display-console-design.md).
 *
 * syslogd draws the log on an image that the display module shows while no client decides
 * about the output. The program makes the screen change hands and says when the log should
 * be there: before any client, after a client that closed its session, and after a client
 * that crashed. The second client is a child process of the program.
 *
 * Both clients show a picture in a mode of another size than the console's, when the list
 * has one. While a picture is on the screen, its client writes numbered lines to the log.
 * When the log returns with these lines, the console was drawn again. An old frame does not
 * have them.
 *
 * The pictures are those of the modes mode (modes.h). The program's has one yellow block
 * and the child's has two.
 *
 * syslogd draws no line of the trace level, which is the level of NOTICE. The numbered
 * lines, the lines about the log and the PASS line are for the screen as well, so they have
 * the debug level.
 *
 * This file holds the steps of both processes. displaytest.c gives them their calls on
 * Vali, and the host test testing/graphics/displaytest_console_back_test.c gives them
 * stand-ins.
 */

#ifndef __DISPLAYTEST_CONSOLE_BACK_H__
#define __DISPLAYTEST_CONSOLE_BACK_H__

#include "modes.h"
#include "session_end.h"

// The size of the console on a monitor that has a mode of 1920x1080. syslogd chooses it
// (4.5 of docs/display-console-design.md).
#define DISPLAY_CONSOLE_BACK_WIDTH  1920U
#define DISPLAY_CONSOLE_BACK_HEIGHT 1080U

// How long the log should be on the screen each time, so a person can read it.
#define DISPLAY_CONSOLE_BACK_LOG_NS (UINT64_C(6) * 1000000000U)

// How long each picture is on the screen. The numbered lines come after half of it.
#define DISPLAY_CONSOLE_BACK_HOLD_NS (UINT64_C(4) * 1000000000U)

// The numbered lines that each client writes.
#define DISPLAY_CONSOLE_BACK_LINES 3U

// How long the program waits for the end of the child. The child waits up to 10 seconds for
// deviced, 10 for the display device, 3 for apply_state and 5 for its picture, and holds the
// picture for 4.
#define DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS (UINT64_C(40) * 1000000000U)

// The option on the command line that makes a process the child, and the whole command line
// the program gives it. The service runtime of the child needs an API path of its own.
#define DISPLAY_CONSOLE_BACK_CHILD_OPTION    "--console-back-child"
#define DISPLAY_CONSOLE_BACK_CHILD_ARGUMENTS \
    "--api-path /service/displaytest-console-back-child " DISPLAY_CONSOLE_BACK_CHILD_OPTION

/**
 * The calls of both processes. displaytest.c gives the Vali ones, which log the failures of
 * their own steps.
 * Modes: The calls that the modes mode has as well. Each gets the context of its own.
 * Open: Opens a control session and reads the number of modes of output 0.
 * Close: Closes the control session and its handle.
 * SpawnChild: Starts the child with display-control and asks processd for its child_exited
 *             event. childOut receives the process handle.
 * WaitChildExit, EndProcess: As in struct DisplaySessionEndCalls.
 */
struct DisplayConsoleBackCalls {
    void*                    Context;
    struct DisplayModesCalls Modes;
    oserr_t (*Open)(
        _In_  void*     context,
        _Out_ uint32_t* modeCountOut);
    oserr_t (*Close)(
        _In_ void* context);
    oserr_t (*SpawnChild)(
        _In_  void*   context,
        _Out_ uuid_t* childOut);
    oserr_t (*WaitChildExit)(
        _In_  void*                           context,
        _In_  uuid_t                          child,
        _In_  uint64_t                        deadline,
        _Out_ struct DisplaySessionEndReport* reportOut);
    void (*EndProcess)(
        _In_ void*                        context,
        _In_ enum DisplaySessionEndEnding how,
        _In_ int                          exitCode);
};

/**
 * @brief Whether a command line is the one of the child.
 */
bool
DisplayConsoleBackIsChild(
    _In_ const char* commandLine);

/**
 * @brief The program's part. Runs the steps in order and stops at the first one that fails:
 * 1. Open no session for 6 seconds. The log of the boot should be on the screen.
 * 2. Open with control and show a picture in the first mode of another size than the
 *    console's that an image can be made for. Without such a mode, show it in mode 0.
 * 3. Hold the picture for 4 seconds, and write numbered lines after half of that time.
 * 4. Close the session. The log should be back with these lines, for 6 seconds.
 * 5. Start the child and wait for its end, which must be a crash. The log should be back
 *    with the lines of the child, for 6 seconds.
 * The last line is a PASS line, or a FAIL line that names the step. The program cannot see
 * the console, so the PASS line is about its own steps. After a step that failed the program
 * keeps a session that is open.
 * @return OS_EOK for a PASS line, or the status of the step that failed. A child that ended
 *         another way or too early gives OS_EUNKNOWN.
 */
oserr_t
DisplayConsoleBackRun(
    _In_ const struct DisplayConsoleBackCalls* calls);

/**
 * @brief The child's part. Shows its picture as the program does in the steps 2 and 3, and
 * then ends by abort() without close, while the picture is on the screen. A child that
 * fails before that ends with exit(1).
 */
void
DisplayConsoleBackChildRun(
    _In_ const struct DisplayConsoleBackCalls* calls);

#endif //!__DISPLAYTEST_CONSOLE_BACK_H__
