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
 * Display board test, the GPU part of the gpu-present mode.
 *
 * The display module made an image and gave the program a shared token for
 * it (share_image). This part imports that token into a graphics session of
 * the V3D driver (import_buffer), lets the V3D clear a square of 4 by 4
 * tiles of 64 by 64 pixels in the middle of the image, one list job for each
 * tile, waits for the jobs as a client (wait_jobs), and checks the pixels
 * through the program's own mapping of the image. Then it lets go of the
 * graphics session. The image stays with the display module, which shows it
 * afterwards (displaytest.c). The gpu-render-wait mode runs the same steps
 * in parts and leaves the wait to the display module (DisplayGpuPrepare to
 * DisplayGpuRelease).
 *
 * The calls to the driver, the result lines and the release come from the
 * V3D board test (testing/target/v3dtest), with the render list of its clear
 * test written for a tile in a larger image (V3dClearBuildListsWithStride).
 * Every line this part logs starts with "displaytest-gpu:".
 */

#ifndef __DISPLAYTEST_GPU_PRESENT_H__
#define __DISPLAYTEST_GPU_PRESENT_H__

#include "../v3dtest/render_list.h"
#include "../v3dtest/test_run.h"

// The prefix of every line of this part.
#define DISPLAY_GPU_PREFIX "displaytest-gpu"

// The square the GPU clears: 4 by 4 tiles of V3D_CLEAR_WIDTH by
// V3D_CLEAR_HEIGHT pixels, one job for each tile.
#define DISPLAY_GPU_TILES_ACROSS 4U
#define DISPLAY_GPU_TILES_DOWN   4U
#define DISPLAY_GPU_TILES        (DISPLAY_GPU_TILES_ACROSS * DISPLAY_GPU_TILES_DOWN)
#define DISPLAY_GPU_SQUARE_WIDTH  (DISPLAY_GPU_TILES_ACROSS * V3D_CLEAR_WIDTH)
#define DISPLAY_GPU_SQUARE_HEIGHT (DISPLAY_GPU_TILES_DOWN * V3D_CLEAR_HEIGHT)

// The list buffer holds the lists of every tile, one V3D_CLEAR_LIST_BYTES
// part each, so each job has its own render list and tile list.
#define DISPLAY_GPU_LIST_BYTES (DISPLAY_GPU_TILES * V3D_CLEAR_LIST_BYTES)

// The colour the program paints the whole image with before the GPU runs,
// as an XRGB8888 pixel: a dark blue. Every pixel outside the square must
// still hold it afterwards.
#define DISPLAY_GPU_BACKGROUND 0x00102040U

// The colour the GPU clears the square to: the clear colour of the V3D
// board test. The store writes its bytes 0x20 0xC0 0x40 0x80, which an
// XRGB8888 pixel reads as red 0x40, green 0xC0 and blue 0x20, a green.
#define DISPLAY_GPU_COLOR V3D_CLEAR_COLOR

// Access modes of a job (graphics_v3d.gr, GraphicsV3dAccess).
#define DISPLAY_GPU_ACCESS_READ  1U
#define DISPLAY_GPU_ACCESS_WRITE 2U

// Feature bit 5 of get_device: imported buffers (graphics.gr).
#define DISPLAY_GPU_FEATURE_IMPORT (UINT64_C(1) << 5)

/**
 * @brief The image the GPU renders into.
 * Token: The shared token of the image, in its wire form (share_image).
 * Width, Height, Stride: The image, as it was created: XRGB8888, rows
 *                        Stride bytes apart.
 * Pixels: The program's own mapping of the image, through its own token, to
 *         paint the background and check the result. Every CPU mapping of a
 *         display image is uncached on the Raspberry Pi.
 */
struct DisplayGpuImage {
    const struct sys_grant_token* Token;
    uint32_t                      Width;
    uint32_t                      Height;
    uint32_t                      Stride;
    volatile uint32_t*            Pixels;
};

/**
 * @brief One run of the GPU part.
 * Run: The run of the V3D board test code: the transport, the session, what
 *      it holds and the result.
 * Version: The list encoding picked from the identity registers.
 * Image, ImageMapping, ImageAddress: The imported image, its mapping and the
 *      GPU address of its first byte.
 * ImageSize: The size of the imported buffer, the token length.
 * List, ListMapping, ListAddress: The list buffer, its mapping and address.
 * SquareX, SquareY: The pixel where the square starts.
 * Lists: The lists of the tile being written.
 */
struct DisplayGpuRun {
    struct V3dTestRun            Run;
    enum V3dClearVersion         Version;
    struct ctt_graphicsobjectref Image;
    struct ctt_graphicsobjectref ImageMapping;
    uint32_t                     ImageAddress;
    uint64_t                     ImageSize;
    struct ctt_graphicsobjectref List;
    struct ctt_graphicsobjectref ListMapping;
    uint32_t                     ListAddress;
    uint32_t                     SquareX;
    uint32_t                     SquareY;
    struct V3dClearLists         Lists;
};

/**
 * @brief Paints every pixel of the image with DISPLAY_GPU_BACKGROUND, before
 * the GPU runs.
 */
__EXTERN void
DisplayGpuPaintBackground(
    _In_ const struct DisplayGpuImage* image);

/**
 * @brief Runs the GPU part: describe the device and check feature bit 5,
 * open a session, describe the GPU, create a context, import and map the
 * image, create and map the list buffer, write the lists of every tile, send
 * one list job for each tile, wait for all of them with wait_jobs, and
 * compare the pixels. Then it lets go of everything it holds in the driver,
 * in reverse order, also after a failure. Each step logs its result, and
 * gpu->Run.Result holds the outcome.
 *
 * @param gpu The run. Zeroed by the call.
 * @param transport How the V3D driver is reached. Must stay valid during the call.
 * @param image The image. Its background must already be painted.
 * @param waitNs How long to wait for the jobs, in nanoseconds.
 */
__EXTERN void
DisplayGpuRender(
    _Out_ struct DisplayGpuRun*          gpu,
    _In_  const struct V3dTestTransport* transport,
    _In_  const struct DisplayGpuImage*  image,
    _In_  uint64_t                       waitNs);

/**
 * @brief The first part of the gpu-render-wait mode: the steps of
 * DisplayGpuRender up to the lists of every tile, without a job. The image
 * is imported then, so the display module can attach the progress record
 * of the session before the jobs are sent. Release with DisplayGpuRelease,
 * also after a failure.
 *
 * @param gpu The run. Zeroed by the call.
 * @param transport How the V3D driver is reached. Must stay valid until the
 *                  release.
 * @param image The image. Its background must already be painted.
 * @param waitNs How long a wait of the run may take, in nanoseconds.
 * @return OS_EOK, or the error of the first step that failed. Each step logs
 *         its result, and gpu->Run.Result holds a failure.
 */
__EXTERN oserr_t
DisplayGpuPrepare(
    _Out_ struct DisplayGpuRun*          gpu,
    _In_  const struct V3dTestTransport* transport,
    _In_  const struct DisplayGpuImage*  image,
    _In_  uint64_t                       waitNs);

/**
 * @brief Sends one list job for each tile and does not wait for them.
 *
 * @param newestOut Receives the request ID of the last job, which is the
 *                  render point of present_rendered.
 * @return OS_EOK, or the error of the first job that was refused (logged).
 */
__EXTERN oserr_t
DisplayGpuSubmit(
    _InOut_ struct DisplayGpuRun* gpu,
    _Out_   uint64_t*             newestOut);

/**
 * @brief Asks the driver without waiting whether every job up to the newest
 * has ended (wait_jobs with a deadline of zero). The program asks right
 * after the display module showed the image, which it may only do once the
 * jobs ended.
 *
 * @return OS_EOK when they ended, OS_ETIMEOUT when one still runs, or the
 *         driver's other answer. A failure is recorded in gpu->Run.Result.
 */
__EXTERN oserr_t
DisplayGpuCheckEnded(
    _InOut_ struct DisplayGpuRun* gpu);

/**
 * @brief Compares the pixels as DisplayGpuRender does after its wait. When
 * they are right, the run has passed.
 *
 * @return OS_EOK, or OS_EUNKNOWN with the first wrong pixel recorded.
 */
__EXTERN oserr_t
DisplayGpuCompare(
    _InOut_ struct DisplayGpuRun*         gpu,
    _In_    const struct DisplayGpuImage* image);

/**
 * @brief Lets go of everything the run holds in the driver, in reverse
 * order of creation, as DisplayGpuRender does at its end.
 */
__EXTERN void
DisplayGpuRelease(
    _InOut_ struct DisplayGpuRun* gpu);

#endif //!__DISPLAYTEST_GPU_PRESENT_H__
