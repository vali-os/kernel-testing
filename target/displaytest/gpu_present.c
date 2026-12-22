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
 * Display board test, the GPU part of the gpu-present mode. The steps, in
 * order:
 * 1. Describe the device, open a session and describe the GPU, as the V3D
 *    board test does (V3dTestOpen). The driver must also set feature bit 5,
 *    imported buffers, which the run checks after the description.
 * 2. Pick the list encoding from the identity registers and create a
 *    context.
 * 3. Import the image from its shared token and map it for the GPU. Create
 *    the list buffer and map it too. The lists need both GPU addresses.
 * 4. Write the lists of every tile into the list buffer through a client
 *    view. CPU access ends before the first job is sent.
 * 5. Send one list job for each tile: the list buffer with Read, the image
 *    with Write. A list job names the image, so the driver begins a device
 *    use of it, which does the cache work if the image ever needed any.
 * 6. Wait for every job with one wait_jobs for the newest request ID. This
 *    is the client wait of the earlier proposal of
 *    docs/display-render-wait-design.md (section 5.0), which the gpu-present
 *    mode keeps, so the program presents only after this answer.
 * 7. Compare the pixels through the program's own mapping of the image: the
 *    square must hold DISPLAY_GPU_COLOR and the rest DISPLAY_GPU_BACKGROUND.
 * The release then lets go of every object in reverse order of creation. The
 * service lets go of its attachment of the image, which stays with the
 * display module.
 *
 * The gpu-render-wait mode runs the same steps in parts, so the display
 * module does the wait of step 6 (stage 4 of the render wait design):
 * DisplayGpuPrepare runs steps 1 to 4, DisplayGpuSubmit step 5. The program
 * then presents with the newest request ID as the render point, and only
 * after the display module showed the image it calls DisplayGpuCheckEnded,
 * DisplayGpuCompare and DisplayGpuRelease.
 */

#include <ddk/utils.h>
#include <string.h>

#include "gpu_present.h"
#include "../v3dtest/test_calls.h"
#include "../v3dtest/test_views.h"

/**
 * @brief The GPU address where tile (column, row) of the square starts.
 * The square starts at whole tiles of the image, and the image rows are
 * Stride bytes apart.
 */
static uint32_t
__TileAddress(
    _In_ const struct DisplayGpuRun*   gpu,
    _In_ const struct DisplayGpuImage* image,
    _In_ uint32_t                      column,
    _In_ uint32_t                      row)
{
    uint32_t x = gpu->SquareX + column * V3D_CLEAR_WIDTH;
    uint32_t y = gpu->SquareY + row * V3D_CLEAR_HEIGHT;

    return gpu->ImageAddress + y * image->Stride + x * V3D_CLEAR_BYTES_PER_PIXEL;
}

/**
 * @brief Checks that the image can hold the square and that its rows fit
 * the store packet, and picks the place of the square: the middle of the
 * image, rounded down to whole tiles.
 */
static oserr_t
__PlaceSquare(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    uint64_t bytes = (uint64_t)image->Stride * image->Height;

    if (image->Width < DISPLAY_GPU_SQUARE_WIDTH || image->Height < DISPLAY_GPU_SQUARE_HEIGHT ||
        image->Stride < image->Width * V3D_CLEAR_BYTES_PER_PIXEL || image->Stride > V3D_CLEAR_MAX_ROW_BYTES) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepCreateBuffers, OS_EINVALPARAMS,
                    "an image of %ux%u with rows of %u bytes cannot hold the square of %ux%u pixels",
                    image->Width, image->Height, image->Stride, DISPLAY_GPU_SQUARE_WIDTH, DISPLAY_GPU_SQUARE_HEIGHT);
        return OS_EINVALPARAMS;
    }
    if (bytes > gpu->ImageSize) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepCreateBuffers, OS_EINVALPARAMS,
                    "the imported image has %llu bytes, its pixels need %llu",
                    (unsigned long long)gpu->ImageSize, (unsigned long long)bytes);
        return OS_EINVALPARAMS;
    }
    gpu->SquareX = ((image->Width - DISPLAY_GPU_SQUARE_WIDTH) / 2U / V3D_CLEAR_WIDTH) * V3D_CLEAR_WIDTH;
    gpu->SquareY = ((image->Height - DISPLAY_GPU_SQUARE_HEIGHT) / 2U / V3D_CLEAR_HEIGHT) * V3D_CLEAR_HEIGHT;
    return OS_EOK;
}

static oserr_t
__ImportStep(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    oserr_t status;

    if ((gpu->Run.Device.Features & DISPLAY_GPU_FEATURE_IMPORT) == 0) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepDescribeDevice, OS_ENOTSUPPORTED,
                    "the driver sets no feature bit 5, it cannot import the image (features 0x%llx)",
                    (unsigned long long)gpu->Run.Device.Features);
        return OS_ENOTSUPPORTED;
    }
    status = V3dTestImportBuffer(&gpu->Run, image->Token, "image", &gpu->Image, &gpu->ImageSize);
    if (status != OS_EOK) {
        return status;
    }
    status = __PlaceSquare(gpu, image);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateBuffer(&gpu->Run, DISPLAY_GPU_LIST_BYTES, "list", &gpu->List);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: create-buffers: ok, imported image of %llu bytes, lists %u bytes", gpu->Run.Result.Prefix,
           (unsigned long long)gpu->ImageSize, DISPLAY_GPU_LIST_BYTES);

    status = V3dTestCreateMapping(&gpu->Run, &gpu->Image, gpu->ImageSize, "image", &gpu->ImageMapping,
                                  &gpu->ImageAddress);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateMapping(&gpu->Run, &gpu->List, DISPLAY_GPU_LIST_BYTES, "list", &gpu->ListMapping,
                                  &gpu->ListAddress);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: map-buffers: ok, image at GPU address 0x%08x, lists at 0x%08x, square at (%u,%u)",
           gpu->Run.Result.Prefix, gpu->ImageAddress, gpu->ListAddress, gpu->SquareX, gpu->SquareY);
    return OS_EOK;
}

/** What __WriteLists needs inside CPU write access of the list buffer. */
struct __ListWork {
    struct DisplayGpuRun*         Gpu;
    const struct DisplayGpuImage* Image;
};

/**
 * @brief Writes the lists of every tile into its part of the list buffer.
 * Runs inside CPU write access of the list buffer.
 */
static oserr_t
__WriteLists(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    struct __ListWork*    work = context;
    struct DisplayGpuRun* gpu = work->Gpu;
    uint32_t              tile;
    oserr_t               status;

    (void)length;
    for (tile = 0; tile < DISPLAY_GPU_TILES; tile++) {
        status = V3dClearBuildListsWithStride(
            gpu->Version,
            gpu->ListAddress + tile * V3D_CLEAR_LIST_BYTES,
            __TileAddress(gpu, work->Image, tile % DISPLAY_GPU_TILES_ACROSS, tile / DISPLAY_GPU_TILES_ACROSS),
            work->Image->Stride,
            DISPLAY_GPU_COLOR,
            V3D_CLEAR_SUPERTILE_ONCE,
            &gpu->Lists
        );
        if (status != OS_EOK) {
            V3dTestFail(&gpu->Run.Result, V3dTestStepWriteList, status, "the lists of tile %u cannot be built",
                        tile);
            return status;
        }
        memcpy(&bytes[tile * V3D_CLEAR_LIST_BYTES], gpu->Lists.Bytes, V3D_CLEAR_LIST_BYTES);
    }
    return OS_EOK;
}

static oserr_t
__WriteListsStep(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    struct __ListWork work = { gpu, image };
    oserr_t           status;

    status = V3dTestWriteBuffer(&gpu->Run, V3dTestStepWriteList, &gpu->List, "list buffer", DISPLAY_GPU_LIST_BYTES,
                                __WriteLists, &work);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: write-list: ok, %u tiles, render list %u bytes and tile list %u bytes each", gpu->Run.Result.Prefix,
           DISPLAY_GPU_TILES, gpu->Lists.RenderLength, gpu->Lists.TileListLength);
    return OS_EOK;
}

/**
 * @brief Sends one list job for each tile. Every tile's lists have the same
 * lengths, because only addresses differ between them.
 */
static oserr_t
__SubmitStep(
    _InOut_ struct DisplayGpuRun* gpu)
{
    struct ctt_graphicsv3daccess      accesses[2];
    struct ctt_graphicsv3dcommandlist commands;
    uint32_t                          start;
    uint32_t                          tile;
    oserr_t                           status;

    for (tile = 0; tile < DISPLAY_GPU_TILES; tile++) {
        start = tile * V3D_CLEAR_LIST_BYTES + V3D_CLEAR_RENDER_LIST_OFFSET;
        memset(accesses, 0, sizeof(accesses));
        memset(&commands, 0, sizeof(commands));
        accesses[0].Mapping = gpu->ListMapping;
        accesses[0].Mode = DISPLAY_GPU_ACCESS_READ;
        accesses[1].Mapping = gpu->ImageMapping;
        accesses[1].Mode = DISPLAY_GPU_ACCESS_WRITE;
        commands.RenderingStart.Mapping = gpu->ListMapping;
        commands.RenderingStart.Offset = start;
        commands.RenderingEnd.Mapping = gpu->ListMapping;
        commands.RenderingEnd.Offset = start + gpu->Lists.RenderLength;
        commands.Accesses = accesses;
        commands.Accesses_count = 2;
        V3dTestSetJobForm(&gpu->Run, &commands);

        status = V3dTestSubmit(&gpu->Run, &commands);
        if (status != OS_EOK) {
            return status;
        }
    }
    NOTICE("%s: submit: ok, %u list jobs, requests 1 to %llu", gpu->Run.Result.Prefix, DISPLAY_GPU_TILES,
           (unsigned long long)(gpu->Run.NextRequestId - 1U));
    return OS_EOK;
}

/**
 * @brief Compares every pixel of the image: DISPLAY_GPU_COLOR inside the
 * square, DISPLAY_GPU_BACKGROUND outside it. Logs the corners of the square
 * first, so a board run shows what the GPU wrote also when the comparison
 * passes. A failure names the first wrong pixel.
 */
static oserr_t
__CompareStep(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    uint32_t rowPixels = image->Stride / V3D_CLEAR_BYTES_PER_PIXEL;
    uint32_t lastX = gpu->SquareX + DISPLAY_GPU_SQUARE_WIDTH - 1U;
    uint32_t lastY = gpu->SquareY + DISPLAY_GPU_SQUARE_HEIGHT - 1U;
    uint32_t mismatches = 0;
    uint32_t firstX = 0;
    uint32_t firstY = 0;
    uint32_t expected;
    uint32_t pixel;
    uint32_t x;
    uint32_t y;

    NOTICE("%s: compare: square corners 0x%08x 0x%08x 0x%08x 0x%08x, outside 0x%08x, expected 0x%08x and 0x%08x",
           gpu->Run.Result.Prefix, image->Pixels[(size_t)gpu->SquareY * rowPixels + gpu->SquareX],
           image->Pixels[(size_t)gpu->SquareY * rowPixels + lastX],
           image->Pixels[(size_t)lastY * rowPixels + gpu->SquareX],
           image->Pixels[(size_t)lastY * rowPixels + lastX], image->Pixels[0], DISPLAY_GPU_COLOR,
           DISPLAY_GPU_BACKGROUND);

    for (y = 0; y < image->Height; y++) {
        for (x = 0; x < image->Width; x++) {
            expected = DISPLAY_GPU_BACKGROUND;
            if (x >= gpu->SquareX && x <= lastX && y >= gpu->SquareY && y <= lastY) {
                expected = DISPLAY_GPU_COLOR;
            }
            pixel = image->Pixels[(size_t)y * rowPixels + x];
            if (pixel == expected) {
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
        V3dTestFail(&gpu->Run.Result, V3dTestStepCompare, OS_EOK,
                    "%u of %u pixels differ, the first at (%u,%u) holds 0x%08x", mismatches,
                    image->Width * image->Height, firstX, firstY,
                    image->Pixels[(size_t)firstY * rowPixels + firstX]);
        return OS_EUNKNOWN;
    }
    NOTICE("%s: compare: ok, the square of %ux%u pixels holds 0x%08x and the other %u pixels 0x%08x",
           gpu->Run.Result.Prefix, DISPLAY_GPU_SQUARE_WIDTH, DISPLAY_GPU_SQUARE_HEIGHT, DISPLAY_GPU_COLOR,
           image->Width * image->Height - DISPLAY_GPU_SQUARE_WIDTH * DISPLAY_GPU_SQUARE_HEIGHT,
           DISPLAY_GPU_BACKGROUND);
    return OS_EOK;
}

static oserr_t
__VersionStep(
    _InOut_ struct DisplayGpuRun* gpu)
{
    const struct ctt_graphicsv3dinfo* info = &gpu->Run.Gpu;

    gpu->Version = (enum V3dClearVersion)V3dTestVersionFromIdentity(info->Core0Ident0, info->Core0Ident1);
    if (gpu->Version == V3dClearVersionUnknown) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepVersion, OS_ENOTSUPPORTED,
                    "V3D %u.%u is neither 4.2 nor 7.1, no render list is known for it",
                    (info->Core0Ident0 >> 24) & 0xFFU, info->Core0Ident1 & 0xFU);
        return OS_ENOTSUPPORTED;
    }
    NOTICE("%s: version: ok, writing the render lists for V3D %u.%u", gpu->Run.Result.Prefix,
           (uint32_t)gpu->Version / 10U, (uint32_t)gpu->Version % 10U);
    return OS_EOK;
}

/**
 * @brief Runs the steps before the jobs in order and stops at the first
 * failure, which the step recorded. The lists need the GPU addresses of both
 * mappings.
 */
static oserr_t
__PrepareSteps(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    oserr_t status;

    status = V3dTestOpen(&gpu->Run);
    if (status != OS_EOK) {
        return status;
    }
    status = __VersionStep(gpu);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateContext(&gpu->Run);
    if (status != OS_EOK) {
        return status;
    }
    status = __ImportStep(gpu, image);
    if (status != OS_EOK) {
        return status;
    }
    return __WriteListsStep(gpu, image);
}

/**
 * @brief Runs the steps in order and stops at the first failure, which the
 * step recorded. The order matters to the driver: the jobs need the lists in
 * memory, and the pixels are only read after the wait said that every job
 * ended.
 */
static void
__RunSteps(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    if (__PrepareSteps(gpu, image) != OS_EOK) {
        return;
    }
    if (__SubmitStep(gpu) != OS_EOK) {
        return;
    }
    if (V3dTestWaitJobs(&gpu->Run) != OS_EOK) {
        return;
    }
    if (__CompareStep(gpu, image) != OS_EOK) {
        return;
    }
    gpu->Run.Result.Verdict = V3dTestPassed;
}

void
DisplayGpuPaintBackground(
    _In_ const struct DisplayGpuImage* image)
{
    uint32_t rowPixels = image->Stride / V3D_CLEAR_BYTES_PER_PIXEL;
    uint32_t x;
    uint32_t y;

    for (y = 0; y < image->Height; y++) {
        for (x = 0; x < image->Width; x++) {
            image->Pixels[(size_t)y * rowPixels + x] = DISPLAY_GPU_BACKGROUND;
        }
    }
}

void
DisplayGpuRender(
    _Out_ struct DisplayGpuRun*          gpu,
    _In_  const struct V3dTestTransport* transport,
    _In_  const struct DisplayGpuImage*  image,
    _In_  uint64_t                       waitNs)
{
    memset(gpu, 0, sizeof(*gpu));
    V3dTestRunInit(&gpu->Run, DISPLAY_GPU_PREFIX, transport, waitNs);
    __RunSteps(gpu, image);
    V3dTestReleaseAll(&gpu->Run);
}

oserr_t
DisplayGpuPrepare(
    _Out_ struct DisplayGpuRun*          gpu,
    _In_  const struct V3dTestTransport* transport,
    _In_  const struct DisplayGpuImage*  image,
    _In_  uint64_t                       waitNs)
{
    memset(gpu, 0, sizeof(*gpu));
    V3dTestRunInit(&gpu->Run, DISPLAY_GPU_PREFIX, transport, waitNs);
    return __PrepareSteps(gpu, image);
}

oserr_t
DisplayGpuSubmit(
    _InOut_ struct DisplayGpuRun* gpu,
    _Out_   uint64_t*             newestOut)
{
    oserr_t status;

    status = __SubmitStep(gpu);
    if (status != OS_EOK) {
        return status;
    }
    *newestOut = gpu->Run.NextRequestId - 1U;
    return OS_EOK;
}

oserr_t
DisplayGpuCheckEnded(
    _InOut_ struct DisplayGpuRun* gpu)
{
    uint64_t newest = gpu->Run.NextRequestId - 1U;
    oserr_t  status;

    if (gpu->Run.Job != V3dTestJobPending || newest == 0) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepWait, OS_EINVALPARAMS, "no job was sent to ask about");
        return OS_EINVALPARAMS;
    }

    // A deadline of zero asks for the answer now. The graphics service answers
    // EOK exactly when the progress record that the display module read has
    // reached the request, so an image shown before its jobs ended is caught
    // here while a job still runs.
    status = V3dCallWaitJobs(&gpu->Run, newest, 0);
    if (status == OS_ETIMEOUT) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepWait, status,
                    "the image was shown while a job up to request %llu still ran", (unsigned long long)newest);
        return status;
    }
    if (status != OS_EOK) {
        V3dTestFail(&gpu->Run.Result, V3dTestStepWait, status, "wait_jobs answered %u", status);
        return status;
    }
    gpu->Run.Job = V3dTestJobEnded;
    NOTICE("%s: ended: ok, every job up to request %llu had ended when the image was shown", gpu->Run.Result.Prefix,
           (unsigned long long)newest);
    return OS_EOK;
}

oserr_t
DisplayGpuCompare(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image)
{
    oserr_t status;

    status = __CompareStep(gpu, image);
    if (status != OS_EOK) {
        return status;
    }
    gpu->Run.Result.Verdict = V3dTestPassed;
    return OS_EOK;
}

void
DisplayGpuRelease(
    _InOut_ struct DisplayGpuRun* gpu)
{
    V3dTestReleaseAll(&gpu->Run);
}
