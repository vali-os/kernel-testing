/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The GPU part of the gpu-present mode of the display board test
 * (testing/target/displaytest/gpu_present.c), built unchanged against the V3D
 * module on the register model (v3d_program_fixture.h). An exporter runs as
 * its own security group and stands in for the display module: it makes the
 * image storage and shares it with any receiver, as share_image does. The
 * program runs as its own group, imports the token into its graphics
 * session and lets the V3D clear a square of 4 by 4 tiles into it.
 *
 * The register model runs no commands, so a GPU stand-in (__GpuStandIn) does
 * what each render job asks: it reads the job's lists through the GPU page
 * table, checks them against V3dClearBuildListsWithStride for that tile, and
 * writes the tile through the page table. It can also write nothing, write
 * the square with the rows of the clear target, or write one pixel too many.
 *
 * Cases:
 * - The pass on V3D 4.2 and 7.1: 16 list jobs, each naming the list buffer
 *   with Read and the image with Write, one render start each, the square in
 *   the exporter's storage and the background around it, the releases in
 *   reverse order, and nothing left in the driver.
 * - A driver without feature bit 5: the run fails at describe-device and
 *   imports nothing.
 * - A revoked token: the run fails at create-buffers.
 * - An image too small for the square: the run fails at create-buffers.
 * - The GPU writes nothing, writes the wrong rows, or writes a pixel outside
 *   the square: the run fails at compare.
 * - The parts of the gpu-render-wait mode on V3D 4.2 and 7.1: the
 *   preparation sends no job, the jobs go out without a wait, and with the
 *   display module's wait stood in by worker steps the check of the ended
 *   jobs and the comparison pass. Asked before the jobs ended, as for an
 *   image shown too early, the check fails at wait.
 */
#include "v3d_program_fixture.h"
#include "shm_host.h"
#include <gpu_present.h>
#include <test_calls.h>
#include <os/convert/grants.h>
#include <os/grants.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Security group of the exporter, as the display module runs as its own
// process.
#define TEST_EXPORTER_GROUP 0x4400U

// The image: large enough for the square with room around it, with rows
// longer than the pixels, so the stride matters.
#define TEST_WIDTH  448U
#define TEST_HEIGHT 384U
#define TEST_STRIDE 2048U
#define TEST_BYTES  (TEST_STRIDE * TEST_HEIGHT)

// Where the program puts the square in that image: the middle, in whole tiles.
#define TEST_SQUARE_X 64U
#define TEST_SQUARE_Y 64U

// How long the program waits for the jobs: the fixture's clock moves 10 ms
// a step, so this is plenty of steps.
#define TEST_WAIT_NS (UINT64_C(3) * 1000000000U)

// Worker steps the stand-in of the display module's wait lets pass at most.
#define TEST_RENDER_WAIT_STEPS 1000U

/** Whether the display module's wait is stood in before the jobs are checked. */
enum __RenderWait {
    __DisplayWaits,
    __ShownTooEarly
};

/** What the GPU stand-in writes for each render job. */
enum __GpuWrites {
    __GpuWritesTiles,
    __GpuWritesNothing,
    // Each tile with the rows of the clear target, as a store that ignored
    // the image's stride would.
    __GpuWritesClearRows,
    // Each tile, and after the last one also the pixel left of the square.
    __GpuWritesOneMore
};

/**
 * The state of one case.
 * Exported: The exporter's attachment and its token.
 * Wire: The token in its wire form, which the program imports.
 * Image: What the program gets: the token and the exporter's mapping, which
 *        stands in for the program's own mapping of the image.
 * RenderStarts: Render starts the stand-in has handled.
 */
static struct {
    OSHandle_t             Exported;
    GrantToken_t           Token;
    struct sys_grant_token Wire;
    struct DisplayGpuImage Image;
    enum __GpuWrites       Gpu;
    uint32_t               RenderStarts;
    struct DisplayGpuRun   Run;
    enum __RenderWait      RenderWait;
} g_test;

/////////////////////////////////////////////////////////////////////////////
// The exporter.

static void
__Export(
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    SHM_t               parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = TEST_BYTES
    };
    GrantTokenOptions_t options = { 0 };
    uuid_t              previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

    assert(SHMCreate(&parameters, &g_test.Exported) == OS_EOK);
    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = GrantTokenTargetTypeAny;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    options.Data.SHM.Length = TEST_BYTES;
    assert(OSGrantTokenCreate(g_test.Exported.ID, &options, &g_test.Token) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
    assert(__ToSysGrantToken(&g_test.Token, &g_test.Wire) == OS_EOK);

    g_test.Image.Token = &g_test.Wire;
    g_test.Image.Width = width;
    g_test.Image.Height = height;
    g_test.Image.Stride = TEST_STRIDE;
    g_test.Image.Pixels = SHMBuffer(&g_test.Exported);
    DisplayGpuPaintBackground(&g_test.Image);
}

/** Revoke the token, as release_image does. */
static void
__Revoke(void)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

    assert(OSGrantTokenRevoke(g_test.Token.ControlHandleID) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

static void
__DropExport(
    _In_ bool revoked)
{
    uuid_t previous;

    if (!revoked) {
        __Revoke();
    }
    previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);
    assert(SHMRelease(&g_test.Exported) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/////////////////////////////////////////////////////////////////////////////
// The GPU stand-in.

/** Write one pixel through the GPU's page table. */
static void
__GpuWritePixel(
    _In_ uint32_t address,
    _In_ uint32_t value)
{
    uint32_t i;

    for (i = 0; i < V3D_CLEAR_BYTES_PER_PIXEL; i++) {
        uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, address + i);

        assert(byte != NULL);
        *byte = (uint8_t)(value >> (8U * i));
    }
}

/**
 * Called after every worker step. On a new render start it finds the tile
 * from the start address, checks the lists the GPU was given, and writes the
 * tile as chosen.
 */
static void
__GpuStandIn(void)
{
    const struct V3dModel*      model = &g_v3dProgram.Module.Model;
    const struct DisplayGpuRun* run = &g_test.Run;
    static struct V3dClearLists expected;
    uint32_t                    rowBytes = g_test.Image.Stride;
    uint32_t                    tile;
    uint32_t                    part;
    uint32_t                    target;
    uint32_t                    x;
    uint32_t                    y;
    uint32_t                    i;

    if (model->Render.Starts == g_test.RenderStarts) {
        return;
    }
    // One job runs at a time, and each takes model ticks, so a step sees at
    // most one new start.
    assert(model->Render.Starts == g_test.RenderStarts + 1U);
    g_test.RenderStarts = model->Render.Starts;

    part = model->Render.Start - run->ListAddress;
    tile = part / V3D_CLEAR_LIST_BYTES;
    assert(tile < DISPLAY_GPU_TILES && part % V3D_CLEAR_LIST_BYTES == V3D_CLEAR_RENDER_LIST_OFFSET);
    target = run->ImageAddress + (TEST_SQUARE_Y + (tile / DISPLAY_GPU_TILES_ACROSS) * V3D_CLEAR_HEIGHT) * rowBytes +
             (TEST_SQUARE_X + (tile % DISPLAY_GPU_TILES_ACROSS) * V3D_CLEAR_WIDTH) * V3D_CLEAR_BYTES_PER_PIXEL;
    assert(V3dClearBuildListsWithStride(run->Version, run->ListAddress + tile * V3D_CLEAR_LIST_BYTES, target, rowBytes,
        DISPLAY_GPU_COLOR, V3D_CLEAR_SUPERTILE_ONCE, &expected) == OS_EOK);
    assert(model->Render.End == model->Render.Start + expected.RenderLength);
    for (i = 0; i < V3D_CLEAR_LIST_BYTES; i++) {
        uint8_t* byte = V3dModelTranslate(model, run->ListAddress + tile * V3D_CLEAR_LIST_BYTES + i);

        assert(byte != NULL && *byte == expected.Bytes[i]);
    }

    if (g_test.Gpu == __GpuWritesNothing) {
        return;
    }
    if (g_test.Gpu == __GpuWritesClearRows) {
        rowBytes = V3D_CLEAR_ROW_BYTES;
    }
    for (y = 0; y < V3D_CLEAR_HEIGHT; y++) {
        for (x = 0; x < V3D_CLEAR_WIDTH; x++) {
            __GpuWritePixel(target + y * rowBytes + x * V3D_CLEAR_BYTES_PER_PIXEL, DISPLAY_GPU_COLOR);
        }
    }
    if (g_test.Gpu == __GpuWritesOneMore && tile == DISPLAY_GPU_TILES - 1U) {
        __GpuWritePixel(run->ImageAddress + TEST_SQUARE_Y * g_test.Image.Stride +
            (TEST_SQUARE_X - 1U) * V3D_CLEAR_BYTES_PER_PIXEL, DISPLAY_GPU_COLOR);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Setup, run and checks.

static void
__Start(
    _In_ enum V3dModelGpu gpu,
    _In_ uint32_t         width,
    _In_ uint32_t         height)
{
    struct V3dProgramHooks hooks = { __GpuStandIn, NULL };

    V3dProgramStart(gpu, &hooks);
    g_test.Gpu = __GpuWritesTiles;
    g_test.RenderStarts = g_v3dProgram.Module.Model.Render.Starts;
    __Export(width, height);
}

static void
__RunGpu(
    _In_ const struct V3dTestTransport* transport)
{
    DisplayGpuRender(&g_test.Run, transport, &g_test.Image, TEST_WAIT_NS);
}

/** Every pixel of the exporter's storage, inside the square or outside. */
static void
__ExpectImage(
    _In_ bool squareWritten)
{
    uint32_t rowPixels = TEST_STRIDE / V3D_CLEAR_BYTES_PER_PIXEL;
    uint32_t expected;
    uint32_t x;
    uint32_t y;

    for (y = 0; y < g_test.Image.Height; y++) {
        for (x = 0; x < g_test.Image.Width; x++) {
            expected = DISPLAY_GPU_BACKGROUND;
            if (squareWritten && x >= TEST_SQUARE_X && x < TEST_SQUARE_X + DISPLAY_GPU_SQUARE_WIDTH &&
                y >= TEST_SQUARE_Y && y < TEST_SQUARE_Y + DISPLAY_GPU_SQUARE_HEIGHT) {
                expected = DISPLAY_GPU_COLOR;
            }
            assert(g_test.Image.Pixels[(size_t)y * rowPixels + x] == expected);
        }
    }
}

/** Finish a case: the program let go of everything, and so does the exporter. */
static void
__Finish(
    _In_ bool revoked)
{
    __DropExport(revoked);
    V3dProgramExpectNothingLeft(&g_test.Run.Run);
    V3dProgramFinish();
}

static void
__Pass(
    _In_ enum V3dModelGpu gpu)
{
    struct V3dProgramRelease releases[DISPLAY_GPU_TILES + 6U];
    uint32_t                 i;

    __Start(gpu, TEST_WIDTH, TEST_HEIGHT);
    V3dProgramRun(__RunGpu);
    V3dProgramExpectSummary(&g_test.Run.Run.Result, "displaytest-gpu: PASS");
    assert(g_test.Run.Version == (gpu == V3dModelV71 ? V3dClearVersion71 : V3dClearVersion42));
    assert(g_test.Run.SquareX == TEST_SQUARE_X && g_test.Run.SquareY == TEST_SQUARE_Y);
    assert(g_test.Run.ImageSize == TEST_BYTES);
    assert(g_v3dProgram.Module.Model.Binning.Starts == 0);
    assert(g_v3dProgram.Module.Model.Render.Starts == DISPLAY_GPU_TILES);
    __ExpectImage(true);

    // Each job is a list job that names the list buffer with Read and the
    // image with Write. The fixture keeps the request of the last one.
    assert(g_v3dProgram.Submits == DISPLAY_GPU_TILES);
    assert(g_v3dProgram.Commands.Flags == 0 && g_v3dProgram.Commands.Accesses_count == 2);
    assert(g_v3dProgram.Accesses[0].Mode == DISPLAY_GPU_ACCESS_READ);
    assert(g_v3dProgram.Accesses[0].Mapping.Slot == g_test.Run.ListMapping.Slot);
    assert(g_v3dProgram.Accesses[1].Mode == DISPLAY_GPU_ACCESS_WRITE);
    assert(g_v3dProgram.Accesses[1].Mapping.Slot == g_test.Run.ImageMapping.Slot);

    // The release goes in reverse order of creation: the completions, the
    // list and image mappings, the list and image buffers, the context and
    // the session.
    for (i = 0; i < DISPLAY_GPU_TILES; i++) {
        releases[i] = (struct V3dProgramRelease) { V3dProgramReleasedCompletion, OS_EOK };
    }
    releases[i++] = (struct V3dProgramRelease) { V3dProgramReleasedMapping, OS_EOK };
    releases[i++] = (struct V3dProgramRelease) { V3dProgramReleasedMapping, OS_EOK };
    releases[i++] = (struct V3dProgramRelease) { V3dProgramReleasedBuffer, OS_EOK };
    releases[i++] = (struct V3dProgramRelease) { V3dProgramReleasedBuffer, OS_EOK };
    releases[i++] = (struct V3dProgramRelease) { V3dProgramReleasedContext, OS_EOK };
    releases[i++] = (struct V3dProgramRelease) { V3dProgramReleasedSession, OS_EOK };
    V3dProgramExpectReleases(releases, i);
    __Finish(false);
}

static void
__NoImportBit(void)
{
    __Start(V3dModelV42, TEST_WIDTH, TEST_HEIGHT);
    g_v3dProgram.ImportBit = V3dProgramImportBitClear;
    V3dProgramRun(__RunGpu);
    V3dProgramExpectFailure(&g_test.Run.Run.Result, V3dTestStepDescribeDevice, OS_ENOTSUPPORTED);
    assert(g_v3dProgram.Module.Model.Render.Starts == 0);
    __ExpectImage(false);
    __Finish(false);
}

static void
__RevokedToken(void)
{
    __Start(V3dModelV42, TEST_WIDTH, TEST_HEIGHT);
    __Revoke();
    V3dProgramRun(__RunGpu);
    V3dProgramExpectFailure(&g_test.Run.Run.Result, V3dTestStepCreateBuffers, OS_EINVALPARAMS);
    __Finish(true);
}

static void
__SmallImage(void)
{
    __Start(V3dModelV42, DISPLAY_GPU_SQUARE_WIDTH - 1U, TEST_HEIGHT);
    V3dProgramRun(__RunGpu);
    V3dProgramExpectFailure(&g_test.Run.Run.Result, V3dTestStepCreateBuffers, OS_EINVALPARAMS);
    assert(g_v3dProgram.Module.Model.Render.Starts == 0);
    __Finish(false);
}

static void
__WrongPixels(
    _In_ enum __GpuWrites writes)
{
    __Start(V3dModelV71, TEST_WIDTH, TEST_HEIGHT);
    g_test.Gpu = writes;
    V3dProgramRun(__RunGpu);
    V3dProgramExpectFailure(&g_test.Run.Run.Result, V3dTestStepCompare, OS_EOK);
    assert(g_v3dProgram.Module.Model.Render.Starts == DISPLAY_GPU_TILES);
    __Finish(false);
}

/**
 * Stands in for the display module's wait: worker steps with the GPU
 * stand-in, as the service runs them while the module holds the present,
 * until a poll says that every job up to newest ended.
 */
static void
__DisplayWait(
    _In_ uint64_t newest)
{
    uuid_t   previous;
    uint32_t step;

    for (step = 0; step < TEST_RENDER_WAIT_STEPS; step++) {
        if (V3dCallWaitJobs(&g_test.Run.Run, newest, 0) == OS_EOK) {
            return;
        }
        previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);
        V3dModuleStep(&g_v3dProgram.Module);
        __GpuStandIn();
        GraphicsShmHostSwitchGroup(previous);
    }
    assert(0 && "the jobs did not end within the steps of the stand-in wait");
}

static void
__RunRenderWait(
    _In_ const struct V3dTestTransport* transport)
{
    uint64_t newest = 0;

    assert(DisplayGpuPrepare(&g_test.Run, transport, &g_test.Image, TEST_WAIT_NS) == OS_EOK);
    // The image is imported and no job went out, so the display module can
    // attach the record of the session first.
    assert(g_v3dProgram.Submits == 0 && g_test.Run.ImageSize == TEST_BYTES);
    assert(DisplayGpuSubmit(&g_test.Run, &newest) == OS_EOK);
    assert(newest == DISPLAY_GPU_TILES && g_v3dProgram.Submits == DISPLAY_GPU_TILES);
    if (g_test.RenderWait == __DisplayWaits) {
        __DisplayWait(newest);
    }
    if (DisplayGpuCheckEnded(&g_test.Run) == OS_EOK) {
        (void)DisplayGpuCompare(&g_test.Run, &g_test.Image);
    } else {
        // The jobs end before the release, so the exporter does not drop its
        // storage while the GPU still maps it.
        __DisplayWait(newest);
    }
    DisplayGpuRelease(&g_test.Run);
}

static void
__RenderWait(
    _In_ enum V3dModelGpu  gpu,
    _In_ enum __RenderWait wait)
{
    __Start(gpu, TEST_WIDTH, TEST_HEIGHT);
    g_test.RenderWait = wait;
    V3dProgramRun(__RunRenderWait);
    if (wait == __DisplayWaits) {
        V3dProgramExpectSummary(&g_test.Run.Run.Result, "displaytest-gpu: PASS");
        assert(g_v3dProgram.Module.Model.Render.Starts == DISPLAY_GPU_TILES);
        __ExpectImage(true);
    } else {
        V3dProgramExpectFailure(&g_test.Run.Run.Result, V3dTestStepWait, OS_ETIMEOUT);
    }
    __Finish(false);
}

int
main(void)
{
    __Pass(V3dModelV42);
    __Pass(V3dModelV71);
    __RenderWait(V3dModelV42, __DisplayWaits);
    __RenderWait(V3dModelV71, __DisplayWaits);
    __RenderWait(V3dModelV42, __ShownTooEarly);
    __NoImportBit();
    __RevokedToken();
    __SmallImage();
    __WrongPixels(__GpuWritesNothing);
    __WrongPixels(__GpuWritesClearRows);
    __WrongPixels(__GpuWritesOneMore);
    puts("graphics displaytest gpu: the GPU part of gpu-present imports the image, renders the square, waits "
         "with wait_jobs and checks every pixel, and fails at the right step otherwise. The parts of "
         "gpu-render-wait send no wait of their own and catch an image shown before its jobs ended");
    return 0;
}
