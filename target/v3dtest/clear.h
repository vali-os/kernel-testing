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
 * V3D board test, the clear test: the steps from the device description to
 * the comparison of the read back pixels, the job time, and the release of
 * everything the test created. Every line it logs starts with "v3d-clear:".
 *
 * The parts every test shares (the transport, the calls, the views, the
 * wait and the release) are in test_run.h, test_calls.h and test_views.h.
 * The render list is in render_list.h. The reset test (reset.h) runs the
 * steps of the clear test that this header exports, under its own prefix.
 */

#ifndef __V3D_CLEAR_H__
#define __V3D_CLEAR_H__

#include "render_list.h"
#include "test_run.h"

// How many times the clear job is sent again after a pass, to measure the
// job time (V3dTestTimeJobs).
#define V3D_CLEAR_TIMED_JOBS 16U

// Access modes of a job (graphics_v3d.gr, GraphicsV3dAccess).
#define V3D_CLEAR_ACCESS_READ  1U
#define V3D_CLEAR_ACCESS_WRITE 2U

/**
 * @brief The clear job: its two accesses, the list with Read and the target
 * with Write, and the job, which points at them.
 */
struct V3dClearJob {
    struct ctt_graphicsv3daccess      Accesses[2];
    struct ctt_graphicsv3dcommandlist Commands;
};

/**
 * @brief One run of the clear test.
 * Run: The run: the transport, the session, what it holds and the result.
 * Version: The list encoding picked from the identity registers.
 * Target, List, TargetMapping, ListMapping: The buffers and mappings.
 * TargetAddress, ListAddress: GPU addresses of the two mappings.
 * ListBytes: The size of the list buffer. V3D_CLEAR_LIST_BYTES for the
 *            clear test, more for the reset test.
 * Lists: The lists as V3dClearBuildLists writes them.
 */
struct V3dClear {
    struct V3dTestRun            Run;
    enum V3dClearVersion         Version;
    struct ctt_graphicsobjectref Target;
    struct ctt_graphicsobjectref List;
    struct ctt_graphicsobjectref TargetMapping;
    struct ctt_graphicsobjectref ListMapping;
    uint32_t                     TargetAddress;
    uint32_t                     ListAddress;
    uint32_t                     ListBytes;
    struct V3dClearLists         Lists;
};

/**
 * @brief Runs every step after the driver was found, measures the job time
 * when the steps passed, and then releases what the steps created, in
 * reverse order, also after a failure. Every step logs its result.
 * clear->Run.Result holds the outcome afterwards.
 *
 * @param clear The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for each job, in nanoseconds.
 * @param timedJobs How many jobs the job time measurement sends. 0 sends
 *                  none. At most V3D_TEST_MAX_TIMED_JOBS.
 */
__EXTERN void
V3dClearRun(
    _Out_ struct V3dClear*               clear,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs,
    _In_  uint32_t                       timedJobs);

/**
 * @brief The first steps of the clear test: describe-device, open-session,
 * describe-gpu, version, create-context, create-buffers and map-buffers.
 * Each step logs its result.
 *
 * @param clear The run, set up with V3dTestRunInit.
 * @param listBytes Size of the list buffer. At least V3D_CLEAR_LIST_BYTES.
 * @return OS_EOK, or the error of the step that failed, which the result
 *         names.
 */
__EXTERN oserr_t
V3dClearSetUp(
    _InOut_ struct V3dClear* clear,
    _In_    uint32_t         listBytes);

/**
 * @brief Builds the clear lists into clear->Lists for the mapped buffers.
 * A failure is recorded at the write-list step.
 */
__EXTERN oserr_t
V3dClearPrepareLists(
    _InOut_ struct V3dClear* clear);

/**
 * @brief The write-list step: writes an image of the list buffer through a
 * client view and logs the lengths of the clear lists.
 *
 * @param clear The run.
 * @param image The bytes to write from the buffer's first byte.
 * @param length Length of image. At most clear->ListBytes.
 * @return OS_EOK, or the error, which the result names.
 */
__EXTERN oserr_t
V3dClearWriteList(
    _InOut_ struct V3dClear* clear,
    _In_    const uint8_t*   image,
    _In_    uint32_t         length);

/** @brief Fills in the clear job for the mapped buffers. */
__EXTERN void
V3dClearBuildJob(
    _In_  const struct V3dClear* clear,
    _Out_ struct V3dClearJob*    jobOut);

/**
 * @brief The submit step of the clear job. Logs the render list addresses.
 * @return OS_EOK, or the error, which the result names.
 */
__EXTERN oserr_t
V3dClearSubmit(
    _InOut_ struct V3dClear*          clear,
    _In_    const struct V3dClearJob* job);

/**
 * @brief The read-back and compare steps: reads the target and compares
 * every pixel with the clear colour.
 * @return OS_EOK, or the error, which the result names.
 */
__EXTERN oserr_t
V3dClearReadBack(
    _InOut_ struct V3dClear* clear);

/**
 * @brief The compare step on the pixels of a target as the clear test lays
 * it out: every pixel must hold the colour. Logs the four corners first, so
 * a board run shows what the GPU wrote even when the comparison passes. A
 * failure names the first wrong pixel, and says so when it holds the colour
 * with red and blue swapped.
 *
 * @param result The result the failure goes to. Its prefix starts the lines.
 * @param pixels The target, V3D_CLEAR_TARGET_BYTES long.
 * @param color The colour every pixel must hold, as V3D_CLEAR_COLOR is given.
 * @return OS_EOK, or OS_EUNKNOWN after the failure was recorded.
 */
__EXTERN oserr_t
V3dClearComparePixels(
    _InOut_ struct V3dTestResult* result,
    _In_    const uint8_t*        pixels,
    _In_    uint32_t              color);

#endif //!__V3D_CLEAR_H__
