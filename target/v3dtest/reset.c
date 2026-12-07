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
 * V3D board test, the reset test: the steps. See reset.h for the list
 * buffer and why the hang list hangs.
 *
 * The order of the steps, and why:
 * 1. The first steps of the clear test (clear.h, V3dClearSetUp): the device,
 *    a session, the GPU version, a context, the target and a list buffer
 *    long enough for the hang list, both mapped.
 * 2. Write the list buffer once: the clear lists, then the hang list. One
 *    write serves both jobs, so the clear job after the reset reads bytes the
 *    CPU wrote before the reset.
 * 3. The hang step: submit a render list job from the start of the hang
 *    list to its end, which names only the list buffer, with Read. Then wait
 *    with a deadline long enough for the hang check and the reset. The job
 *    must end with OS_ETIMEOUT, the error the hang check gives it. The hang
 *    job must not name the target. The service passes the error of a failed
 *    job on to every later job that reads or writes a buffer the failed job
 *    wrote (librt/libos/include/os/buffer_access.h), so the clear job would
 *    end with OS_ETIMEOUT too. A failed reader passes nothing on.
 * 4. Submit the clear job on the same buffers and mappings, wait, read the
 *    target back and compare every pixel. The hang list drew nothing, so the
 *    clear colour in every pixel shows that the GPU works after the reset
 *    and that the mappings survived it.
 * The release then lets go of every object in reverse order of creation:
 * the clear job's completion, the hung job's completion, the two mappings,
 * the two buffers, the context and the session.
 */

#include <ddk/utils.h>
#include <string.h>

#include "reset.h"

// The prefix of every line of the test.
#define V3D_RESET_PREFIX "v3d-reset"

// Nanoseconds in a millisecond, for the hang times in the output.
#define V3D_RESET_NS_PER_MS 1000000U

oserr_t
V3dResetBuildHangList(
    _InOut_ uint8_t* image,
    _In_    size_t   length)
{
    if (length < V3D_RESET_LIST_BYTES) {
        return OS_EBUFFER;
    }
    memset(image + V3D_RESET_HANG_LIST_OFFSET, V3D_RESET_NOP_OPCODE, V3D_RESET_HANG_LIST_BYTES);
    return OS_EOK;
}

/**
 * @brief Writes the list buffer: the clear test's image, the hang list after
 * it, zero up to the end.
 */
static oserr_t
__WriteListStep(
    _In_ struct V3dReset* reset)
{
    struct V3dClear* clear = &reset->Clear;
    oserr_t          status;

    status = V3dClearPrepareLists(clear);
    if (status != OS_EOK) {
        return status;
    }
    memset(reset->Image, 0, sizeof(reset->Image));
    memcpy(reset->Image, clear->Lists.Bytes, V3D_CLEAR_LIST_BYTES);
    status = V3dResetBuildHangList(reset->Image, sizeof(reset->Image));
    if (status != OS_EOK) {
        V3dTestFail(&clear->Run.Result, V3dTestStepWriteList, status, "building the hang list failed: %u", status);
        return status;
    }
    status = V3dClearWriteList(clear, reset->Image, V3D_RESET_LIST_BYTES);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("v3d-reset: write-list: ok, the hang list is %u NOP packets at offset %u", V3D_RESET_HANG_LIST_BYTES,
           V3D_RESET_HANG_LIST_OFFSET);
    return OS_EOK;
}

/**
 * @brief The hang job: the hang list as its render list, and one access, the
 * list buffer with Read. The clear job's first access is exactly that.
 */
static void
__BuildHangJob(
    _In_  const struct V3dReset* reset,
    _Out_ struct V3dClearJob*    jobOut)
{
    V3dClearBuildJob(&reset->Clear, jobOut);
    jobOut->Commands.Accesses_count = 1;
    jobOut->Commands.RenderingStart.Offset = V3D_RESET_HANG_LIST_OFFSET;
    jobOut->Commands.RenderingEnd.Offset = V3D_RESET_HANG_LIST_OFFSET + V3D_RESET_HANG_LIST_BYTES;
}

/**
 * @brief The hang step: sends the hang job and waits for the driver to find
 * the hang and reset the GPU. A failure is recorded at the hang step, apart
 * from a refused submit, which the submit step records as for every job.
 */
static oserr_t
__HangStep(
    _In_ struct V3dReset* reset)
{
    struct V3dTestRun* run = &reset->Clear.Run;
    struct V3dClearJob job;
    oserr_t            result;
    oserr_t            status;

    __BuildHangJob(reset, &job);
    status = V3dTestSubmit(run, &job.Commands);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("v3d-reset: hang: sent the hang list 0x%08x to 0x%08x, waiting up to %llu ms for the reset",
           reset->Clear.ListAddress + V3D_RESET_HANG_LIST_OFFSET,
           reset->Clear.ListAddress + V3D_RESET_HANG_LIST_OFFSET + V3D_RESET_HANG_LIST_BYTES,
           (unsigned long long)(reset->HangWaitNs / V3D_RESET_NS_PER_MS));

    status = V3dTestWaitJob(run, reset->HangWaitNs, &result);
    if (status == OS_ETIMEOUT) {
        V3dTestFail(&run->Result, V3dTestStepHang, status,
                    "the hung job did not end within %llu ms, the driver did not reset the GPU",
                    (unsigned long long)(reset->HangWaitNs / V3D_RESET_NS_PER_MS));
        return status;
    }
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepHang, status, "wait_completion answered %u", status);
        return status;
    }
    reset->HangResult = result;
    reset->HangNs = run->JobNs;
    if (result == OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepHang, OS_EOK,
                    "the hang list ended without an error after %llu ms, the GPU did not hang",
                    (unsigned long long)(reset->HangNs / V3D_RESET_NS_PER_MS));
        return OS_EUNKNOWN;
    }
    if (result != OS_ETIMEOUT) {
        V3dTestFail(&run->Result, V3dTestStepHang, result,
                    "the hung job ended with error %u after %llu ms, the hang check ends it with %u", result,
                    (unsigned long long)(reset->HangNs / V3D_RESET_NS_PER_MS), OS_ETIMEOUT);
        return result;
    }
    NOTICE("v3d-reset: hang: ok, the driver ended the hung job %llu ms after it was sent, with error %u "
           "(OS_ETIMEOUT)", (unsigned long long)(reset->HangNs / V3D_RESET_NS_PER_MS), result);
    return OS_EOK;
}

/**
 * @brief The clear job after the reset, on the same buffers and mappings:
 * submit, wait, read back and compare.
 */
static oserr_t
__ClearAfterResetStep(
    _In_ struct V3dReset* reset)
{
    struct V3dClear*   clear = &reset->Clear;
    struct V3dClearJob job;
    oserr_t            status;

    V3dClearBuildJob(clear, &job);
    status = V3dClearSubmit(clear, &job);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestWait(&clear->Run);
    if (status != OS_EOK) {
        return status;
    }
    return V3dClearReadBack(clear);
}

/**
 * @brief Runs the steps in order until one fails. A failed step has recorded
 * itself in the result.
 */
static void
__RunSteps(
    _In_ struct V3dReset* reset)
{
    oserr_t (*steps[])(struct V3dReset*) = {
        __WriteListStep,
        __HangStep,
        __ClearAfterResetStep
    };
    size_t i;

    if (V3dClearSetUp(&reset->Clear, V3D_RESET_LIST_BYTES) != OS_EOK) {
        return;
    }
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (steps[i](reset) != OS_EOK) {
            return;
        }
    }
    reset->Clear.Run.Result.Verdict = V3dTestPassed;
}

void
V3dResetRun(
    _Out_ struct V3dReset*               reset,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs,
    _In_  uint64_t                       hangWaitNs)
{
    memset(reset, 0, sizeof(*reset));
    V3dTestRunInit(&reset->Clear.Run, V3D_RESET_PREFIX, transport, waitNs);
    reset->HangWaitNs = hangWaitNs;

    __RunSteps(reset);
    V3dTestReleaseAll(&reset->Clear.Run);
}
