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
 * displaytest graphics-end mode (stage 4 of
 * docs/display-session-end-design.md).
 *
 * The program shares a display image and starts a second process of itself,
 * the child. The child opens a graphics session, imports its session handle,
 * imports the image, maps it for the GPU, creates a buffer of its own and
 * ends without a release or close. The program waits for processd's
 * child_exited event, opens a graphics session itself and imports the same
 * image. The graphics service allows one live import of a token in all
 * sessions and answers OS_EBUSY to a second one (import_buffer in
 * protocols/contracts/graphics.gr), so the program's import succeeds only
 * once the session of the child is gone with its buffers and mappings.
 *
 * It runs two cases, one after the other: the child ends with exit(0), and
 * the child ends with abort(), as in the session-end mode (session_end.h),
 * whose case names and report check it uses.
 *
 * This file holds the steps of both processes. They call the V3D driver with
 * the calls of the V3D board test (testing/target/v3dtest). displaytest.c
 * gives them the other calls on Vali, and the host test testing/graphics/
 * displaytest_graphics_end_test.c gives them stand-ins and runs the steps
 * against the V3D module. Every line of the program starts with
 * "displaytest:" or "displaytest-graphics-end:", every line of the child
 * with "displaytest-graphics-child:".
 */

#ifndef __DISPLAYTEST_GRAPHICS_END_H__
#define __DISPLAYTEST_GRAPHICS_END_H__

#include "../v3dtest/test_run.h"
#include "session_end.h"

// The name of the mode in the log lines.
#define DISPLAY_GRAPHICS_END_MODE "graphics-end"

// The prefixes of the lines of the V3D board test code: the program's own
// graphics session, and that of the child.
#define DISPLAY_GRAPHICS_END_PREFIX       "displaytest-graphics-end"
#define DISPLAY_GRAPHICS_END_CHILD_PREFIX "displaytest-graphics-child"

// The size of the buffer the child creates and leaves behind.
#define DISPLAY_GRAPHICS_END_BUFFER_BYTES (UINT64_C(1024) * 1024U)

// How long the program tries to import the image after the child_exited
// event, and the pause between two tries. processd closes the child's
// handles right after it sent the event, and the graphics module ends the
// session when its cleanup job runs next.
#define DISPLAY_GRAPHICS_END_IMPORT_WAIT_NS  (UINT64_C(3) * 1000000000U)
#define DISPLAY_GRAPHICS_END_IMPORT_PAUSE_NS (UINT64_C(20) * 1000000U)

// The API path of the child's service runtime, followed by the name of its
// case. Each child gets another path, as in the session-end mode.
#define DISPLAY_GRAPHICS_END_CHILD_API_PATH "/service/displaytest-graphics-child-"

// The options on the command line of the child: its case, and the token of
// the image as the hexadecimal digits of its 32 bit words.
#define DISPLAY_GRAPHICS_END_CHILD_OPTION "--graphics-end-child"
#define DISPLAY_GRAPHICS_END_TOKEN_OPTION "--image-token"

/**
 * The calls of both processes that do not go to the V3D driver.
 * displaytest.c gives the Vali ones, which log their own failures.
 * Transport: How the V3D driver is reached.
 * SpawnChild: Starts a child of the case with the token of the image on its
 *             command line, without capabilities, and asks processd for its
 *             child_exited event. childOut receives the process handle.
 * WaitChildExit, EndProcess, Now, Sleep: As in struct
 *             DisplaySessionEndCalls.
 */
struct DisplayGraphicsEndCalls {
    void*                          Context;
    const struct V3dTestTransport* Transport;
    oserr_t (*SpawnChild)(
        _In_  void*                         context,
        _In_  enum DisplaySessionEndCase    which,
        _In_  const struct sys_grant_token* image,
        _Out_ uuid_t*                       childOut);
    oserr_t (*WaitChildExit)(
        _In_  void*                           context,
        _In_  uuid_t                          child,
        _In_  uint64_t                        deadline,
        _Out_ struct DisplaySessionEndReport* reportOut);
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
 * @brief Writes the command line of the child of a case: the API path its
 * service runtime needs, the case and the token of the image.
 * @return OS_EOK, or OS_EBUFFER when length is too small.
 */
oserr_t
DisplayGraphicsEndChildArguments(
    _In_  enum DisplaySessionEndCase    which,
    _In_  const struct sys_grant_token* image,
    _Out_ char*                         buffer,
    _In_  size_t                        length);

/**
 * @brief Reads the case and the token of the image from the command line of
 * the child.
 * @return OS_EOK for a child, OS_ENOENT for a command line without the
 *         option of the case (the program itself), or OS_EINVALPARAMS for
 *         an unknown case or a token that is missing or not complete.
 */
oserr_t
DisplayGraphicsEndChildOptions(
    _In_  const char*                 commandLine,
    _Out_ enum DisplaySessionEndCase* whichOut,
    _Out_ struct sys_grant_token*     imageOut);

/**
 * @brief The program's part: both cases, one after the other. Logs one line
 * for each step, and a PASS line or a FAIL line at the end. Each wait has a
 * time limit.
 *
 * @param calls The calls.
 * @param run The run of the program's graphics sessions. Zeroed by the call.
 * @param image The shared token of the display image (share_image). It must
 *              stay valid during the call.
 * @return OS_EOK when both cases passed, otherwise the first failure.
 */
oserr_t
DisplayGraphicsEndRun(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    const struct sys_grant_token*         image);

/**
 * @brief The child's part: opens a graphics session, imports and maps the
 * image, creates a buffer and ends without a release or close, by exit(0) or
 * by abort(). A child that fails before that ends with exit(1), which the
 * program sees as a failed case.
 */
void
DisplayGraphicsEndChildRun(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    enum DisplaySessionEndCase            which,
    _In_    const struct sys_grant_token*         image);

#endif //!__DISPLAYTEST_GRAPHICS_END_H__
