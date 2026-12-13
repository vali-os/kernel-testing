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
 * V3D board test, the clear test: the steps.
 *
 * The order of the steps, and why:
 * 1. Describe the device (get_device), and check that it is a V3D service
 *    with buffers, GPU mappings and client views.
 * 2. Open a session. Every later call names it.
 * 3. Describe the GPU (describe_gpu) and pick the list encoding from the
 *    identity registers.
 * 4. Create a context, the target buffer and the list buffer, and map both
 *    buffers for the GPU. The list needs the GPU addresses of both.
 * 5. Write the lists into the list buffer through a client view. CPU access
 *    ends before the job is submitted. The driver begins its device use of
 *    the buffer before the GPU starts, and that waits for CPU access to end
 *    (test_views.h says why).
 * 6. Submit one list job: the list buffer with Read, the target with Write.
 *    A list job names every buffer it uses, so it runs on a driver that
 *    offers list jobs only too. The session tests (session.c) send the same
 *    lists as a session job.
 * 7. Wait for the job with a deadline, and check its result.
 * 8. Read the target back through a client view and compare every pixel.
 * 9. After a pass, send the same job again a number of times and log how
 *    long each took (test_run.h, V3dTestTimeJobs). The target is cleared
 *    to the same colour each time.
 * The release then lets go of every object in reverse order of creation.
 *
 * The reset test (reset.c) runs the same steps on the same target and list
 * layout, with a longer list buffer, so the steps it needs are exported
 * here. Every line takes its prefix from the run.
 */

#include <ddk/utils.h>
#include <string.h>

#include "clear.h"
#include "test_views.h"

// The prefix of every line of the test.
#define V3D_CLEAR_PREFIX "v3d-clear"

// The test checks a few pixels by name in its output: the four corners.
#define V3D_CLEAR_LAST_X (V3D_CLEAR_WIDTH - 1U)
#define V3D_CLEAR_LAST_Y (V3D_CLEAR_HEIGHT - 1U)

static oserr_t
__VersionStep(
    _In_ struct V3dClear* clear)
{
    const struct ctt_graphicsv3dinfo* gpu = &clear->Run.Gpu;

    clear->Version = (enum V3dClearVersion)V3dTestVersionFromIdentity(gpu->Core0Ident0, gpu->Core0Ident1);
    if (clear->Version == V3dClearVersionUnknown) {
        V3dTestFail(&clear->Run.Result, V3dTestStepVersion, OS_ENOTSUPPORTED,
                    "V3D %u.%u is neither 4.2 nor 7.1, no render list is known for it",
                    (gpu->Core0Ident0 >> 24) & 0xFFU, gpu->Core0Ident1 & 0xFU);
        return OS_ENOTSUPPORTED;
    }
    NOTICE("%s: version: ok, writing the render list for V3D %u.%u", clear->Run.Result.Prefix,
           (uint32_t)clear->Version / 10U, (uint32_t)clear->Version % 10U);
    return OS_EOK;
}

static oserr_t
__CreateContextStep(
    _In_ struct V3dClear* clear)
{
    return V3dTestCreateContext(&clear->Run);
}

static oserr_t
__CreateBuffersStep(
    _In_ struct V3dClear* clear)
{
    oserr_t status;

    status = V3dTestCreateBuffer(&clear->Run, V3D_CLEAR_TARGET_BYTES, "target", &clear->Target);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateBuffer(&clear->Run, clear->ListBytes, "list", &clear->List);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: create-buffers: ok, target %u bytes, lists %u bytes", clear->Run.Result.Prefix,
           V3D_CLEAR_TARGET_BYTES, clear->ListBytes);
    return OS_EOK;
}

static oserr_t
__MapBuffersStep(
    _In_ struct V3dClear* clear)
{
    oserr_t status;

    status = V3dTestCreateMapping(&clear->Run, &clear->Target, V3D_CLEAR_TARGET_BYTES, "target",
                                  &clear->TargetMapping, &clear->TargetAddress);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateMapping(&clear->Run, &clear->List, clear->ListBytes, "list", &clear->ListMapping,
                                  &clear->ListAddress);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: map-buffers: ok, target at GPU address 0x%08x, lists at 0x%08x", clear->Run.Result.Prefix,
           clear->TargetAddress, clear->ListAddress);
    return OS_EOK;
}

/**
 * The image __CopyImage writes into the list buffer.
 * Bytes, Length: The image, from the buffer's first byte.
 */
struct __ListImage {
    const uint8_t* Bytes;
    uint32_t       Length;
};

/** Copies the image into the mapped list buffer. Runs inside CPU write access. */
static oserr_t
__CopyImage(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    const struct __ListImage* image = context;
    (void)length;

    memcpy(bytes, image->Bytes, image->Length);
    return OS_EOK;
}

oserr_t
V3dClearPrepareLists(
    _InOut_ struct V3dClear* clear)
{
    oserr_t status;

    status = V3dClearBuildLists(clear->Version, clear->ListAddress, clear->TargetAddress, V3D_CLEAR_COLOR,
                                V3D_CLEAR_SUPERTILE_ONCE, &clear->Lists);
    if (status != OS_EOK) {
        V3dTestFail(&clear->Run.Result, V3dTestStepWriteList, status, "building the lists failed: %u", status);
    }
    return status;
}

oserr_t
V3dClearWriteList(
    _InOut_ struct V3dClear* clear,
    _In_    const uint8_t*   image,
    _In_    uint32_t         length)
{
    struct __ListImage listImage = { image, length };
    oserr_t            status;

    status = V3dTestWriteBuffer(&clear->Run, V3dTestStepWriteList, &clear->List, "list buffer", length,
                                __CopyImage, &listImage);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: write-list: ok, render list %u bytes, generic tile list %u bytes", clear->Run.Result.Prefix,
           clear->Lists.RenderLength, clear->Lists.TileListLength);
    return OS_EOK;
}

/**
 * @brief Builds the lists and copies them into the list buffer through a
 * client view. CPU access ends before the view closes, and before the job is
 * submitted.
 */
static oserr_t
__WriteListStep(
    _In_ struct V3dClear* clear)
{
    oserr_t status;

    status = V3dClearPrepareLists(clear);
    if (status != OS_EOK) {
        return status;
    }
    return V3dClearWriteList(clear, clear->Lists.Bytes, V3D_CLEAR_LIST_BYTES);
}

void
V3dClearBuildJob(
    _In_  const struct V3dClear* clear,
    _Out_ struct V3dClearJob*    jobOut)
{
    memset(jobOut, 0, sizeof(*jobOut));
    jobOut->Accesses[0].Mapping = clear->ListMapping;
    jobOut->Accesses[0].Mode = V3D_CLEAR_ACCESS_READ;
    jobOut->Accesses[1].Mapping = clear->TargetMapping;
    jobOut->Accesses[1].Mode = V3D_CLEAR_ACCESS_WRITE;

    jobOut->Commands.RenderingStart.Mapping = clear->ListMapping;
    jobOut->Commands.RenderingStart.Offset = V3D_CLEAR_RENDER_LIST_OFFSET;
    jobOut->Commands.RenderingEnd.Mapping = clear->ListMapping;
    jobOut->Commands.RenderingEnd.Offset = V3D_CLEAR_RENDER_LIST_OFFSET + clear->Lists.RenderLength;
    jobOut->Commands.Accesses = jobOut->Accesses;
    jobOut->Commands.Accesses_count = 2;
}

oserr_t
V3dClearSubmit(
    _InOut_ struct V3dClear*          clear,
    _In_    const struct V3dClearJob* job)
{
    oserr_t status;

    status = V3dTestSubmit(&clear->Run, &job->Commands);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: submit: ok, render list 0x%08x to 0x%08x", clear->Run.Result.Prefix,
           clear->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET,
           clear->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET + clear->Lists.RenderLength);
    return OS_EOK;
}

static uint32_t
__Pixel(
    _In_ const uint8_t* pixels,
    _In_ uint32_t       x,
    _In_ uint32_t       y)
{
    const uint8_t* pixel = &pixels[y * V3D_CLEAR_ROW_BYTES + x * V3D_CLEAR_BYTES_PER_PIXEL];

    return (uint32_t)pixel[0] | ((uint32_t)pixel[1] << 8) | ((uint32_t)pixel[2] << 16) | ((uint32_t)pixel[3] << 24);
}

// A colour with red and blue swapped, which a wrong channel order in the
// store would give.
static uint32_t
__SwappedColor(
    _In_ uint32_t color)
{
    uint32_t red = color & 0xFFU;
    uint32_t blue = (color >> 16) & 0xFFU;

    return (color & 0xFF00FF00U) | (red << 16) | blue;
}

oserr_t
V3dClearComparePixels(
    _InOut_ struct V3dTestResult* result,
    _In_    const uint8_t*        pixels,
    _In_    uint32_t              color)
{
    uint32_t mismatches = 0;
    uint32_t firstX = 0;
    uint32_t firstY = 0;
    uint32_t x;
    uint32_t y;

    NOTICE("%s: compare: corners (0,0) 0x%08x (%u,0) 0x%08x (0,%u) 0x%08x (%u,%u) 0x%08x, expected 0x%08x",
           result->Prefix, __Pixel(pixels, 0, 0), V3D_CLEAR_LAST_X, __Pixel(pixels, V3D_CLEAR_LAST_X, 0), V3D_CLEAR_LAST_Y,
           __Pixel(pixels, 0, V3D_CLEAR_LAST_Y), V3D_CLEAR_LAST_X, V3D_CLEAR_LAST_Y,
           __Pixel(pixels, V3D_CLEAR_LAST_X, V3D_CLEAR_LAST_Y), color);

    for (y = 0; y < V3D_CLEAR_HEIGHT; y++) {
        for (x = 0; x < V3D_CLEAR_WIDTH; x++) {
            if (__Pixel(pixels, x, y) == color) {
                continue;
            }
            if (mismatches == 0) {
                firstX = x;
                firstY = y;
            }
            mismatches++;
        }
    }

    if (mismatches != 0) {
        uint32_t first = __Pixel(pixels, firstX, firstY);

        V3dTestFail(result, V3dTestStepCompare, OS_EOK,
                    "%u of %u pixels differ, the first at (%u,%u) holds 0x%08x, expected 0x%08x%s", mismatches,
                    V3D_CLEAR_WIDTH * V3D_CLEAR_HEIGHT, firstX, firstY, first, color,
                    first == __SwappedColor(color) ? " (red and blue swapped)" : "");
        return OS_EUNKNOWN;
    }
    NOTICE("%s: compare: ok, all %u pixels hold 0x%08x", result->Prefix, V3D_CLEAR_WIDTH * V3D_CLEAR_HEIGHT, color);
    return OS_EOK;
}

/**
 * @brief Compares every pixel with the clear colour (V3dClearComparePixels).
 * Runs inside CPU read access of the target.
 */
static oserr_t
__Compare(
    _In_ void*    context,
    _In_ uint8_t* pixels,
    _In_ size_t   length)
{
    struct V3dClear* clear = context;
    (void)length;

    return V3dClearComparePixels(&clear->Run.Result, pixels, V3D_CLEAR_COLOR);
}

oserr_t
V3dClearReadBack(
    _InOut_ struct V3dClear* clear)
{
    return V3dTestReadBuffer(&clear->Run, &clear->Target, "target", V3D_CLEAR_TARGET_BYTES, __Compare, clear);
}

oserr_t
V3dClearSetUp(
    _InOut_ struct V3dClear* clear,
    _In_    uint32_t         listBytes)
{
    oserr_t (*steps[])(struct V3dClear*) = {
        __VersionStep,
        __CreateContextStep,
        __CreateBuffersStep,
        __MapBuffersStep
    };
    oserr_t status;
    size_t  i;

    clear->ListBytes = listBytes;
    status = V3dTestOpen(&clear->Run);
    if (status != OS_EOK) {
        return status;
    }
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        status = steps[i](clear);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * @brief Runs the steps in order until one fails. A failed step has recorded
 * itself in the result. After a pass the job time is measured.
 */
static void
__RunSteps(
    _In_ struct V3dClear* clear,
    _In_ uint32_t         timedJobs)
{
    struct V3dClearJob job;

    if (V3dClearSetUp(clear, V3D_CLEAR_LIST_BYTES) != OS_EOK || __WriteListStep(clear) != OS_EOK) {
        return;
    }
    V3dClearBuildJob(clear, &job);
    if (V3dClearSubmit(clear, &job) != OS_EOK || V3dTestWait(&clear->Run) != OS_EOK) {
        return;
    }
    if (V3dClearReadBack(clear) != OS_EOK) {
        return;
    }
    clear->Run.Result.Verdict = V3dTestPassed;

    // The measurement lets go of each of its completions at once, so the
    // completion of the first job stays the last object the run holds.
    if (timedJobs != 0) {
        V3dTestTimeJobs(&clear->Run, &job.Commands, timedJobs);
    }
}

void
V3dClearRun(
    _Out_ struct V3dClear*               clear,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs,
    _In_  uint32_t                       timedJobs)
{
    memset(clear, 0, sizeof(*clear));
    V3dTestRunInit(&clear->Run, V3D_CLEAR_PREFIX, transport, waitNs);

    __RunSteps(clear, timedJobs);
    V3dTestReleaseAll(&clear->Run);
}
