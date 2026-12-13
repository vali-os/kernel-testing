/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The triangle test of the V3D board test (testing/target/v3dtest) against
 * the real driver, on the host. The test's steps (triangle.c, its tables,
 * loader, layout and check, and the shared test_run.c, test_calls.c,
 * test_views.c) run unchanged, as a client of the V3D module's graphics
 * service over the host transport, on the register model (see
 * v3d_program_fixture.h).
 *
 * The register model runs command lists without rendering, so this test
 * plays the GPU's part: when the render executor starts, it reads every
 * buffer of the job through the GPU's page table, and then draws into the
 * target. It draws a picture of its own: a pixel is covered when its centre
 * lies inside the triangle. It stores the picture with Mesa's own tiling
 * code (v3d_triangle_tiling_mesa.c), not with the program's.
 *
 * Checked in every run that reached the GPU:
 * - what the program sent: one job with an access for every buffer, the
 *   lists and the other data with Read (1), the tile allocation, the tile
 *   state and the target with Write (2), and the list positions and tile
 *   ranges of the table,
 * - what the GPU was given: the binning start and end, the render start and
 *   end, the tile allocation address and size and the tile state address in
 *   the registers,
 * - that the binner started while the driver handled submit_cl, before the
 *   module's worker ran a step,
 * - the loader: every buffer as the GPU reads it holds the recorded bytes,
 *   zero after them, and in every address field the GPU address the driver
 *   gave the field's target buffer plus the recorded offset,
 * - one device use of every buffer, begun before binning started and ended
 *   after the render executor stopped, and the client views: a read and
 *   write view of every buffer with recorded bytes or address fields, then a
 *   read only view of the target,
 * - the release of everything in reverse order, and nothing left behind.
 *
 * Cases, on V3D 4.2 and 7.1 where noted:
 * - The GPU draws the triangle (4.2, 7.1): PASS, and the program's picture
 *   of the target is the stand-in's.
 * - The GPU leaves the target untouched: FAIL at compare, every checked
 *   pixel reads 0.
 * - The GPU draws with red and blue swapped: FAIL at compare, the first
 *   pixel inside the triangle is named as swapped.
 * - The GPU draws the triangle 12 pixels to the right, or stores the picture
 *   row after row instead of tiled: FAIL at compare.
 * - The job hangs and the reset ends it with an error: FAIL at job.
 * - The job hangs and the wait times out first: FAIL at wait, with the
 *   context and the session busy until the driver ends the job.
 * - The third buffer finds no storage: FAIL at create-buffers, and the two
 *   before it are released.
 * - describe_gpu reports V3D 5.0: FAIL at version, before anything is created.
 * - The job sent as a session job, as the session triangle test sends it
 *   (4.2, 7.1): PASS. The request has the session job flag and no accesses,
 *   and the driver takes a device use only of the four buffers the lists and
 *   the tile ranges name. The GPU reads the shaders, the vertices and the
 *   uniforms, and writes the target, without a use.
 */
#include "v3d_program_fixture.h"
#include "v3d_triangle_tiling_mesa.h"
#include <triangle.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The waits of the cases: long enough for the reset to end a hung job, and
// shorter than the hang check.
#define TEST_LONG_WAIT_NS  (UINT64_C(5) * 1000000000U)
#define TEST_SHORT_WAIT_NS (UINT64_C(100) * 1000000U)

// The largest buffer of the tables, and the target as a plain image.
#define TEST_BUFFER_BYTES (32U * 1024U)
#define TEST_IMAGE_BYTES  (V3D_TRIANGLE_MAX_SIDE * V3D_TRIANGLE_MAX_SIDE * 4U)

// How far the shifted triangle lies to the right, in pixels.
#define TEST_SHIFT 12

// Access modes of a job (graphics_v3d.gr, GraphicsV3dAccess), and the
// session job flag (Flags bit 0).
#define TEST_ACCESS_READ      1U
#define TEST_ACCESS_WRITE     2U
#define TEST_FLAG_SESSION_JOB 1U

/** What the stand-in of the GPU does with the target once rendering started. */
enum __GpuDraws {
    __GpuDrawsNothing,
    __GpuDrawsTriangle,
    __GpuDrawsSwapped,
    __GpuDrawsShifted,
    __GpuDrawsRowByRow
};

/**
 * The test.
 * Triangle: The program's run.
 * Prefix: The prefix the run is given.
 * Form: The form of the job the run sends.
 * WaitNs: How long the run waits for its job.
 * Gpu: What the GPU stand-in draws.
 * RenderStarts: Render starts the stand-in has seen.
 * Binning, Render: The lists the executors were given, start and end.
 * Seen: Every buffer of the job as the GPU read it through the page table
 *       when rendering started.
 * Image: The picture the stand-in drew, row after row.
 * Drawn: The target's buffer as the stand-in wrote it through the page table.
 */
static struct {
    struct V3dTriangle  Triangle;
    const char*         Prefix;
    enum V3dTestJobForm Form;
    uint64_t            WaitNs;
    enum __GpuDraws     Gpu;
    uint32_t            RenderStarts;
    uint32_t            Binning[2];
    uint32_t            Render[2];
    uint8_t             Seen[V3D_TRIANGLE_MAX_BUFFERS][TEST_BUFFER_BYTES];
    uint8_t             Image[TEST_IMAGE_BYTES];
    uint8_t             Drawn[TEST_BUFFER_BYTES];
} g_test;

/////////////////////////////////////////////////////////////////////////////
// The GPU stand-in.

/** Whether the centre of pixel (x, y) lies inside the triangle, shifted right by shift pixels. */
static bool
__Covered(
    _In_ const struct V3dTriangleJob* job,
    _In_ int64_t                      x,
    _In_ int64_t                      y,
    _In_ int64_t                      shift)
{
    int64_t px = 2 * x + 1;
    int64_t py = 2 * y + 1;
    int64_t sign = 0;
    int     i;

    for (i = 0; i < 3; i++) {
        int64_t ax = 2 * ((int64_t)job->Corners[i][0] + shift);
        int64_t ay = 2 * (int64_t)job->Corners[i][1];
        int64_t bx = 2 * ((int64_t)job->Corners[(i + 1) % 3][0] + shift);
        int64_t by = 2 * (int64_t)job->Corners[(i + 1) % 3][1];
        int64_t edge = (bx - ax) * (py - ay) - (by - ay) * (px - ax);

        if (edge == 0 || (sign != 0 && (edge > 0) != (sign > 0))) {
            return false;
        }
        sign = edge;
    }
    return true;
}

static uint32_t
__Swapped(
    _In_ uint32_t color)
{
    return (color & 0xFF00FF00U) | ((color & 0xFFU) << 16) | ((color >> 16) & 0xFFU);
}

/** Draws the chosen picture into g_test.Image, row after row. */
static void
__DrawImage(
    _In_ const struct V3dTriangleJob* job)
{
    uint32_t color = g_test.Gpu == __GpuDrawsSwapped ? __Swapped(job->TriangleColor) : job->TriangleColor;
    int64_t  shift = g_test.Gpu == __GpuDrawsShifted ? TEST_SHIFT : 0;
    uint32_t x;
    uint32_t y;
    uint32_t i;

    for (y = 0; y < job->Target.Height; y++) {
        for (x = 0; x < job->Target.Width; x++) {
            uint32_t value = __Covered(job, x, y, shift) ? color : job->ClearColor;
            uint8_t* pixel = &g_test.Image[(y * job->Target.Width + x) * 4U];

            for (i = 0; i < 4; i++) {
                pixel[i] = (uint8_t)(value >> (8U * i));
            }
        }
    }
}

/** Writes bytes into a buffer of the job through the GPU's page table. */
static void
__GpuWrite(
    _In_ uint32_t       address,
    _In_ const uint8_t* bytes,
    _In_ uint32_t       length)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, address + i);

        assert(byte != NULL);
        *byte = bytes[i];
    }
}

/**
 * Called after every worker step. On the first render start of the job, it
 * records what the GPU was given and draws into the target as chosen.
 */
static void
__GpuStandIn(void)
{
    const struct V3dModel*       model = &g_v3dProgram.Module.Model;
    const struct V3dTriangle*    triangle = &g_test.Triangle;
    const struct V3dTriangleJob* job = triangle->Job;
    uint32_t                     targetSize;
    uint32_t                     i;
    uint32_t                     j;

    if (model->Render.Starts == g_test.RenderStarts) {
        return;
    }
    g_test.RenderStarts = model->Render.Starts;
    g_test.Binning[0] = model->Binning.Start;
    g_test.Binning[1] = model->Binning.End;
    g_test.Render[0] = model->Render.Start;
    g_test.Render[1] = model->Render.End;
    for (i = 0; i < job->BufferCount; i++) {
        for (j = 0; j < job->Buffers[i].Size; j++) {
            uint8_t* byte = V3dModelTranslate(model, triangle->Addresses[i] + j);

            assert(byte != NULL);
            g_test.Seen[i][j] = *byte;
        }
    }

    if (g_test.Gpu == __GpuDrawsNothing) {
        return;
    }
    __DrawImage(job);
    targetSize = job->Buffers[job->Target.Buffer].Size;
    assert(targetSize <= TEST_BUFFER_BYTES);
    memset(g_test.Drawn, 0, sizeof(g_test.Drawn));
    if (g_test.Gpu == __GpuDrawsRowByRow) {
        memcpy(g_test.Drawn + job->Target.Offset, g_test.Image, job->Target.Width * job->Target.Height * 4U);
    } else {
        v3d_triangle_mesa_store_uif(g_test.Drawn + job->Target.Offset, g_test.Image, job->Target.BytesPerPixel,
                                    job->Target.PaddedHeight, job->Target.Width, job->Target.Height);
    }
    __GpuWrite(triangle->Addresses[job->Target.Buffer], g_test.Drawn, targetSize);
}

/**
 * Which buffer of the job a device page belongs to: the page table entry of
 * each buffer's first GPU page holds the device page the GPU reaches.
 */
static bool
__BufferAt(
    _In_  uint64_t  address,
    _Out_ uint32_t* bufferOut)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;
    uint32_t               i;

    if (model->TableBase == 0) {
        return false;
    }
    for (i = 0; i < g_test.Triangle.MappingCount; i++) {
        uint64_t page = (uint64_t)(V3dModelEntry(model, g_test.Triangle.Addresses[i]) & MODEL_PTE_FRAME_MASK)
            << MODEL_PAGE_SHIFT;

        if (page == address) {
            *bufferOut = i;
            return true;
        }
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Setup, run and checks.

static void
__Start(
    _In_ enum V3dModelGpu gpu)
{
    struct V3dProgramHooks hooks = { __GpuStandIn, __BufferAt };

    V3dProgramStart(gpu, &hooks);
    g_test.Prefix = "v3d-triangle";
    g_test.Form = V3dTestJobFormList;
    g_test.Gpu = __GpuDrawsNothing;
    g_test.RenderStarts = g_v3dProgram.Module.Model.Render.Starts;
    memset(g_test.Seen, 0, sizeof(g_test.Seen));
}

static void
__RunTriangle(
    _In_ const struct V3dTestTransport* transport)
{
    V3dTriangleRun(&g_test.Triangle, g_test.Prefix, g_test.Form, transport, g_test.WaitNs);
}

static void
__Run(
    _In_ uint64_t waitNs)
{
    g_test.WaitNs = waitNs;
    V3dProgramRun(__RunTriangle);
}

/** The recorded job of the GPU of the fixture. */
static const struct V3dTriangleJob*
__JobOf(
    _In_ enum V3dModelGpu gpu)
{
    return gpu == V3dModelV71 ? &g_v3dTriangle71 : &g_v3dTriangle42;
}

/** The access mode each role needs, written down here apart from the program. */
static uint32_t
__ModeOf(
    _In_ enum V3dTriangleRole role)
{
    switch (role) {
        case V3dTriangleRoleTileAllocation:
        case V3dTriangleRoleTileState:
        case V3dTriangleRoleRenderTarget:
            return TEST_ACCESS_WRITE;
        case V3dTriangleRoleBinningList:
        case V3dTriangleRoleRenderList:
        case V3dTriangleRoleOtherData:
            return TEST_ACCESS_READ;
    }
    assert(0 && "a role of no known mode");
    return 0;
}

static void
__ExpectPosition(
    _In_ const struct ctt_graphicsv3dposition* sent,
    _In_ const struct V3dTrianglePosition*     recorded)
{
    assert(V3dProgramSameObject(&sent->Mapping, &g_test.Triangle.Mappings[recorded->Buffer]));
    assert(sent->Offset == recorded->Offset);
}

static void
__ExpectRange(
    _In_ const struct ctt_graphicsmappingrange* sent,
    _In_ const struct V3dTriangleRange*         recorded)
{
    assert(V3dProgramSameObject(&sent->Mapping, &g_test.Triangle.Mappings[recorded->Buffer]));
    assert(sent->Offset == recorded->Offset && sent->Length == recorded->Length);
}

/**
 * What the program sent: one job with the lists and tile ranges of the
 * table and no dependencies. A list job has an access for every buffer in
 * the mode of its role and no flags. A session job has no accesses and the
 * session job flag.
 */
static void
__ExpectJobRequest(
    _In_ const struct V3dTriangleJob* job)
{
    const struct ctt_graphicsv3dcommandlist* commands = &g_v3dProgram.Commands;
    uint32_t                                 i;

    assert(g_v3dProgram.Submits == 1);
    if (g_test.Form == V3dTestJobFormSession) {
        assert(commands->Accesses_count == 0 && commands->Flags == TEST_FLAG_SESSION_JOB);
    } else {
        assert(commands->Accesses_count == job->BufferCount && commands->Flags == 0);
    }
    for (i = 0; i < commands->Accesses_count; i++) {
        assert(V3dProgramSameObject(&g_v3dProgram.Accesses[i].Mapping, &g_test.Triangle.Mappings[i]));
        assert(g_v3dProgram.Accesses[i].Mode == __ModeOf(job->Buffers[i].Role));
    }
    __ExpectPosition(&commands->BinningStart, &job->BinningStart);
    __ExpectPosition(&commands->BinningEnd, &job->BinningEnd);
    __ExpectPosition(&commands->RenderingStart, &job->RenderingStart);
    __ExpectPosition(&commands->RenderingEnd, &job->RenderingEnd);
    __ExpectRange(&commands->TileAllocation, &job->TileAllocation);
    __ExpectRange(&commands->TileState, &job->TileState);
    assert(commands->BinningDependencies_count == 0 && commands->RenderingDependencies_count == 0);
}

/** The GPU address of a place in a buffer of the job. */
static uint32_t
__Address(
    _In_ uint32_t buffer,
    _In_ uint32_t offset)
{
    return g_test.Triangle.Addresses[buffer] + offset;
}

/**
 * What the GPU was given: both lists in the executors, and the tile
 * allocation and the tile state in the registers. Nothing blocks the job in
 * the core, so the driver starts the binner while it handles submit_cl. When
 * the answer arrived, no worker step had run, the binner had started and the
 * render executor had not.
 */
static void
__ExpectRegisters(
    _In_ const struct V3dTriangleJob* job)
{
    const struct V3dModel*               model = &g_v3dProgram.Module.Model;
    const struct V3dProgramSubmitAnswer* answer = &g_v3dProgram.Answers[0];
    uint32_t                             write;

    assert(answer->Steps == 0 && answer->BinningStarts == 1 && answer->RenderStarts == 0);
    assert(model->Binning.Starts == 1 && model->Render.Starts == 1);
    assert(g_test.Binning[0] == __Address(job->BinningStart.Buffer, job->BinningStart.Offset));
    assert(g_test.Binning[1] == __Address(job->BinningEnd.Buffer, job->BinningEnd.Offset));
    assert(g_test.Render[0] == __Address(job->RenderingStart.Buffer, job->RenderingStart.Offset));
    assert(g_test.Render[1] == __Address(job->RenderingEnd.Buffer, job->RenderingEnd.Offset));
    write = V3dModelFindWrite(model, 0, V3dModelCore, MODEL_CLE_BINNING_TILE_MEMORY);
    assert(write < model->WriteCount);
    assert(model->Writes[write].Value == __Address(job->TileAllocation.Buffer, job->TileAllocation.Offset));
    write = V3dModelFindWrite(model, 0, V3dModelCore, MODEL_CLE_BINNING_TILE_MEMORY_SIZE);
    assert(write < model->WriteCount && model->Writes[write].Value == job->TileAllocation.Length);
    write = V3dModelFindWrite(model, 0, V3dModelCore, MODEL_CLE_BINNING_TILE_STATE);
    assert(write < model->WriteCount);
    assert(model->Writes[write].Value ==
           (__Address(job->TileState.Buffer, job->TileState.Offset) | MODEL_CLE_TILE_STATE_ENABLE));
}

/**
 * The loader, as the GPU sees its work: every buffer holds the recorded
 * bytes and zero after them, apart from the address fields, which hold the
 * GPU address of their target plus the recorded offset.
 */
static void
__ExpectLoaded(
    _In_ const struct V3dTriangleJob* job)
{
    static uint8_t expected[TEST_BUFFER_BYTES];
    uint32_t       i;
    uint32_t       j;

    for (i = 0; i < job->BufferCount; i++) {
        const struct V3dTriangleBuffer* buffer = &job->Buffers[i];

        assert(buffer->Size <= TEST_BUFFER_BYTES);
        memset(expected, 0, buffer->Size);
        if (buffer->ByteCount != 0) {
            memcpy(expected, buffer->Bytes, buffer->ByteCount);
        }
        for (j = 0; j < job->AddressCount; j++) {
            const struct V3dTriangleAddress* field = &job->Addresses[j];
            uint32_t                         value = g_test.Triangle.Addresses[field->Target] + field->TargetOffset;

            if (field->Buffer == i) {
                expected[field->Offset] = (uint8_t)value;
                expected[field->Offset + 1U] = (uint8_t)(value >> 8);
                expected[field->Offset + 2U] = (uint8_t)(value >> 16);
                expected[field->Offset + 3U] = (uint8_t)(value >> 24);
            }
        }
        if (memcmp(g_test.Seen[i], expected, buffer->Size) != 0) {
            fprintf(stderr, "V3D %u: buffer %u differs from the loaded table\n", job->Version, i);
            assert(0 && "the GPU read other bytes than the table and the addresses give");
        }
    }
    assert(g_test.Triangle.FieldsSet == job->AddressCount);
}

/** How a job's device uses must lie against the executors. */
enum __UseTiming {
    // Each began before binning started and ended after the render
    // executor stopped.
    __UsesAroundJob,
    // Each began and ended once, whenever: a job that the reset ended.
    __UsesBegunAndEnded
};

/**
 * Whether the driver takes a device use of a buffer of the job: of every
 * buffer for a list job, and for a session job only of the buffers that its
 * list positions and tile ranges name.
 */
static bool
__UsedByDriver(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     buffer)
{
    if (g_test.Form == V3dTestJobFormList) {
        return true;
    }
    return buffer == job->BinningStart.Buffer || buffer == job->BinningEnd.Buffer ||
           buffer == job->RenderingStart.Buffer || buffer == job->RenderingEnd.Buffer ||
           buffer == job->TileAllocation.Buffer || buffer == job->TileState.Buffer;
}

/** One device use of every buffer the driver takes one of, begun and ended once, and none of the others. */
static void
__ExpectDeviceUses(
    _In_ const struct V3dTriangleJob* job,
    _In_ enum __UseTiming             timing)
{
    uint32_t began[V3D_TRIANGLE_MAX_BUFFERS] = { 0 };
    uint32_t ended[V3D_TRIANGLE_MAX_BUFFERS] = { 0 };
    uint32_t i;

    for (i = 0; i < g_v3dProgram.UseCount; i++) {
        const struct V3dProgramUse* use = &g_v3dProgram.Uses[i];

        assert(use->Buffer < job->BufferCount);
        if (use->Event == V3dProgramUseBegan) {
            assert(began[use->Buffer] == 0);
            began[use->Buffer]++;
            if (timing == __UsesAroundJob) {
                assert(use->BinningStarts == 0 && use->RenderStarts == 0);
            }
        } else {
            assert(began[use->Buffer] == 1 && ended[use->Buffer] == 0);
            ended[use->Buffer]++;
            if (timing == __UsesAroundJob) {
                assert(use->RenderStarts == 1 && use->RenderState == V3dModelThreadIdle);
            }
        }
    }
    for (i = 0; i < job->BufferCount; i++) {
        uint32_t uses = __UsedByDriver(job, i) ? 1U : 0U;

        assert(began[i] == uses && ended[i] == uses);
    }
}

/**
 * The client views: a read and write view of every buffer with recorded
 * bytes or address fields, in the order of the job, and, when the run
 * reached the read back, a read only view of the target. The target gets no
 * view before, because it holds nothing recorded.
 */
static void
__ExpectViews(
    _In_ const struct V3dTriangleJob* job,
    _In_ bool                         readBack)
{
    uint32_t written = 0;
    uint32_t i;

    for (i = 0; i < job->BufferCount; i++) {
        bool content = job->Buffers[i].ByteCount != 0;
        uint32_t j;

        for (j = 0; j < job->AddressCount; j++) {
            content = content || job->Addresses[j].Buffer == i;
        }
        if (!content) {
            continue;
        }
        assert(i != job->Target.Buffer);
        assert(written < g_v3dProgram.ViewCount);
        assert(V3dProgramSameObject(&g_v3dProgram.Views[written].Buffer, &g_test.Triangle.Buffers[i]));
        assert(g_v3dProgram.Views[written].Access == CTT_GRAPHICSVIEWACCESS_READ_WRITE);
        written++;
    }
    assert(g_v3dProgram.ViewCount == written + (readBack ? 1U : 0U));
    if (readBack) {
        assert(V3dProgramSameObject(&g_v3dProgram.Views[written].Buffer,
                                    &g_test.Triangle.Buffers[job->Target.Buffer]));
        assert(g_v3dProgram.Views[written].Access == CTT_GRAPHICSVIEWACCESS_READ);
    }
}

/**
 * The releases of a run that created every buffer: the completion when the
 * job was sent, every mapping and every buffer from the last one back, the
 * context and the session. contextStatus is the answer of the context and
 * the session.
 */
static void
__ExpectReleasesOfJob(
    _In_ const struct V3dTriangleJob* job,
    _In_ bool                         submitted,
    _In_ oserr_t                      contextStatus)
{
    struct V3dProgramRelease expected[V3D_PROGRAM_MAX_RELEASES];
    uint32_t                 count = 0;
    uint32_t                 i;

    if (submitted) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedCompletion, OS_EOK };
    }
    for (i = 0; i < job->BufferCount; i++) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedMapping, OS_EOK };
    }
    for (i = 0; i < job->BufferCount; i++) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedBuffer, OS_EOK };
    }
    expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedContext, contextStatus };
    expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedSession, contextStatus };
    V3dProgramExpectReleases(expected, count);
}

/**
 * The program's picture of the target as the GPU left it: for each line and
 * each block, the character of the pixel the stand-in drew at the block's
 * checked pixel.
 */
static void
__ExpectPicture(
    _In_ const struct V3dTriangleJob* job)
{
    char     line[V3D_TRIANGLE_MAX_SIDE / V3D_TRIANGLE_PICTURE_STEP + 1U];
    uint32_t lines = job->Target.Height / V3D_TRIANGLE_PICTURE_STEP;
    uint32_t i;
    uint32_t column;

    for (i = 0; i < lines; i++) {
        uint32_t y = (lines - 1U - i) * V3D_TRIANGLE_PICTURE_STEP + V3D_TRIANGLE_SAMPLE_INSET;

        V3dTrianglePictureLine(job, g_test.Drawn, i, line, sizeof(line));
        assert(strlen(line) == job->Target.Width / V3D_TRIANGLE_PICTURE_STEP);
        for (column = 0; line[column] != '\0'; column++) {
            uint32_t       x = column * V3D_TRIANGLE_PICTURE_STEP + V3D_TRIANGLE_SAMPLE_INSET;
            const uint8_t* pixel = &g_test.Image[(y * job->Target.Width + x) * 4U];
            uint32_t       value = (uint32_t)pixel[0] | ((uint32_t)pixel[1] << 8) | ((uint32_t)pixel[2] << 16) |
                                   ((uint32_t)pixel[3] << 24);
            char           expected = value == job->TriangleColor ? '#' : value == job->ClearColor ? '.' : '?';

            assert(line[column] == expected);
        }
    }
}

static void
__ExpectSummary(
    _In_ const char* expected)
{
    V3dProgramExpectSummary(&g_test.Triangle.Run.Result, expected);
}

static void
__ExpectNothingLeft(void)
{
    V3dProgramExpectNothingLeft(&g_test.Triangle.Run);
}

/** Everything a run that reached the GPU must show, whatever the GPU drew. */
static void
__ExpectJobRan(
    _In_ const struct V3dTriangleJob* job)
{
    assert(g_test.Triangle.Job == job);
    __ExpectJobRequest(job);
    __ExpectRegisters(job);
    __ExpectLoaded(job);
    __ExpectDeviceUses(job, __UsesAroundJob);
    __ExpectViews(job, true);
    __ExpectReleasesOfJob(job, true, OS_EOK);
}

/////////////////////////////////////////////////////////////////////////////
// The cases.

static void
__DrawsTriangleCase(
    _In_ enum V3dModelGpu gpu)
{
    const struct V3dTriangleJob* job = __JobOf(gpu);

    __Start(gpu);
    g_test.Gpu = __GpuDrawsTriangle;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectSummary("v3d-triangle: PASS");
    __ExpectJobRan(job);
    __ExpectPicture(job);
    assert(g_test.Triangle.Outcome.Inside > 0 && g_test.Triangle.Outcome.Outside > 0);
    assert(g_test.Triangle.Outcome.Mismatches == 0);
    assert(g_test.Triangle.Run.Job == V3dTestJobEnded);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/** The first pixel the check looks at that lies inside the triangle, in the order of the check. */
static void
__FirstInside(
    _In_  const struct V3dTriangleJob* job,
    _Out_ uint32_t*                    xOut,
    _Out_ uint32_t*                    yOut)
{
    uint32_t x;
    uint32_t y;

    for (y = V3D_TRIANGLE_SAMPLE_INSET; y < job->Target.Height; y += V3D_TRIANGLE_PICTURE_STEP) {
        for (x = V3D_TRIANGLE_SAMPLE_INSET; x < job->Target.Width; x += V3D_TRIANGLE_PICTURE_STEP) {
            if (V3dTrianglePlaceOf(job, x, y) == V3dTriangleInside) {
                *xOut = x;
                *yOut = y;
                return;
            }
        }
    }
    assert(0 && "no checked pixel lies inside the triangle");
}

/**
 * The GPU leaves the target as the program wrote it, all zero: every
 * checked pixel differs, the first one at (2,2).
 */
static void
__DrawsNothingCase(void)
{
    const struct V3dTriangleJob* job = __JobOf(V3dModelV42);
    const struct V3dTriangleOutcome* outcome = &g_test.Triangle.Outcome;
    char                         expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV42);
    __Run(TEST_LONG_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepCompare, OS_EOK);
    assert(outcome->Mismatches == outcome->Inside + outcome->Outside);
    snprintf(expected, sizeof(expected), "v3d-triangle: FAIL at compare: %u of %u pixels differ, the first at "
             "(2,2) holds 0x00000000, expected 0x%08x", outcome->Mismatches, outcome->Mismatches, job->ClearColor);
    __ExpectSummary(expected);
    __ExpectJobRan(job);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The GPU draws with red and blue swapped: only the pixels inside differ,
 * and the first of them is named as swapped. The picture marks them '?'.
 */
static void
__DrawsSwappedCase(void)
{
    const struct V3dTriangleJob*     job = __JobOf(V3dModelV71);
    const struct V3dTriangleOutcome* outcome = &g_test.Triangle.Outcome;
    char                             expected[V3D_TEST_REASON_BYTES + 64U];
    uint32_t                         x;
    uint32_t                         y;

    __Start(V3dModelV71);
    g_test.Gpu = __GpuDrawsSwapped;
    __Run(TEST_LONG_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepCompare, OS_EOK);
    __FirstInside(job, &x, &y);
    assert(outcome->Mismatches == outcome->Inside);
    snprintf(expected, sizeof(expected), "v3d-triangle: FAIL at compare: %u of %u pixels differ, the first at "
             "(%u,%u) holds 0x%08x, expected 0x%08x (red and blue swapped)", outcome->Inside,
             outcome->Inside + outcome->Outside, x, y, __Swapped(job->TriangleColor), job->TriangleColor);
    __ExpectSummary(expected);
    __ExpectJobRan(job);
    __ExpectPicture(job);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The GPU draws the triangle in the wrong place, or stores the right picture
 * row after row instead of in the tiled layout. Both fail the comparison.
 */
static void
__DrawsWrongPlaceCase(
    _In_ enum V3dModelGpu gpu,
    _In_ enum __GpuDraws  draws)
{
    const struct V3dTriangleJob* job = __JobOf(gpu);

    __Start(gpu);
    g_test.Gpu = draws;
    __Run(TEST_LONG_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepCompare, OS_EOK);
    assert(g_test.Triangle.Outcome.Mismatches > 0);
    assert(g_test.Triangle.Outcome.Mismatches < g_test.Triangle.Outcome.Inside + g_test.Triangle.Outcome.Outside);
    assert(strstr(g_test.Triangle.Run.Result.Reason, "swapped") == NULL);
    __ExpectJobRan(job);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/** The job hangs, and the driver's reset ends it with an error: FAIL at job. */
static void
__JobFailsCase(void)
{
    const struct V3dTriangleJob* job = __JobOf(V3dModelV71);

    __Start(V3dModelV71);
    V3dProgramHangNextJob();
    __Run(TEST_LONG_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepJob, g_test.Triangle.Run.Result.Status);
    assert(g_test.Triangle.Run.Result.Status != OS_EOK);
    assert(strncmp(g_test.Triangle.Run.Result.Reason, "the job ended with error ", 25) == 0);
    assert(g_test.Triangle.Run.Job == V3dTestJobEnded);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectJobRequest(job);
    __ExpectLoaded(job);
    __ExpectDeviceUses(job, __UsesBegunAndEnded);
    __ExpectViews(job, false);
    __ExpectReleasesOfJob(job, true, OS_EOK);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The job hangs, and the wait times out before the reset: FAIL at wait. The
 * context and the session are busy until the driver ends the job, and then
 * the driver finishes their release.
 */
static void
__WaitTimesOutCase(void)
{
    const struct V3dTriangleJob* job = __JobOf(V3dModelV42);

    __Start(V3dModelV42);
    V3dProgramHangNextJob();
    __Run(TEST_SHORT_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepWait, OS_ETIMEOUT);
    __ExpectSummary("v3d-triangle: FAIL at wait: the job did not end within 100 ms");
    assert(g_test.Triangle.Run.Job == V3dTestJobPending);
    assert(g_v3dProgram.Module.Model.PowerCycles == 0);
    __ExpectReleasesOfJob(job, true, OS_EBUSY);
    __ExpectNothingLeft();
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectJobRequest(job);
    __ExpectDeviceUses(job, __UsesBegunAndEnded);
    __ExpectViews(job, false);
    V3dProgramFinish();
}

/**
 * The third buffer finds no storage: FAIL at create-buffers. The two
 * buffers before it, the context and the session are released, in that
 * order, and nothing reached the GPU.
 */
static void
__BufferFailsCase(void)
{
    static const struct V3dProgramRelease expected[] = {
        { V3dProgramReleasedBuffer,  OS_EOK },
        { V3dProgramReleasedBuffer,  OS_EOK },
        { V3dProgramReleasedContext, OS_EOK },
        { V3dProgramReleasedSession, OS_EOK }
    };

    __Start(V3dModelV71);
    g_v3dProgram.FailBufferCreate = 3;
    __Run(TEST_LONG_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepCreateBuffers,
                            g_test.Triangle.Run.Result.Status);
    assert(g_test.Triangle.Run.Result.Status != OS_EOK);
    assert(g_test.Triangle.BufferCount == 2 && g_v3dProgram.BufferCreates == 3);
    V3dProgramExpectReleases(expected, 4);
    assert(g_v3dProgram.Submits == 0 && g_v3dProgram.ViewCount == 0 && g_v3dProgram.UseCount == 0);
    assert(g_v3dProgram.Module.Model.Binning.Starts == 0 && g_v3dProgram.Module.Model.Render.Starts == 0);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/** describe_gpu reports V3D 5.0: FAIL at version, with only the session to release. */
static void
__UnknownVersionCase(void)
{
    static const struct V3dProgramRelease expected[] = { { V3dProgramReleasedSession, OS_EOK } };

    __Start(V3dModelV42);
    g_v3dProgram.Identity = V3dProgramIdentityVersion50;
    __Run(TEST_LONG_WAIT_NS);
    V3dProgramExpectFailure(&g_test.Triangle.Run.Result, V3dTestStepVersion, OS_ENOTSUPPORTED);
    __ExpectSummary("v3d-triangle: FAIL at version: V3D 5.0 is neither 4.2 nor 7.1, no job was recorded for it");
    assert(g_test.Triangle.Job == NULL && g_v3dProgram.BufferCreates == 0);
    V3dProgramExpectReleases(expected, 1);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The program runs the triangle test a second time after the reset test,
 * with another prefix. Every line and the summary carry it, and the longest
 * line still fits the system log (V3dProgramRun checks that).
 */
static void
__AfterResetPrefixCase(void)
{
    const struct V3dTriangleJob* job = __JobOf(V3dModelV71);

    __Start(V3dModelV71);
    g_test.Prefix = "v3d-triangle-after-reset";
    g_test.Gpu = __GpuDrawsTriangle;
    __Run(TEST_LONG_WAIT_NS);
    assert(strcmp(g_test.Triangle.Run.Result.Prefix, "v3d-triangle-after-reset") == 0);
    __ExpectSummary("v3d-triangle-after-reset: PASS");
    __ExpectJobRan(job);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The session triangle test: the same job as a session job. It passes with
 * the same picture, and the driver took device uses only of the buffers the
 * job names through its lists and tile ranges (__ExpectDeviceUses), which
 * the recorded jobs keep in four buffers: the binning list, the render list,
 * the tile allocation and the tile state.
 */
static void
__SessionJobCase(
    _In_ enum V3dModelGpu gpu)
{
    const struct V3dTriangleJob* job = __JobOf(gpu);
    uint32_t                     named = 0;
    uint32_t                     i;

    __Start(gpu);
    g_test.Prefix = "v3d-session-triangle";
    g_test.Form = V3dTestJobFormSession;
    g_test.Gpu = __GpuDrawsTriangle;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectSummary("v3d-session-triangle: PASS");
    __ExpectJobRan(job);
    __ExpectPicture(job);
    for (i = 0; i < job->BufferCount; i++) {
        named += __UsedByDriver(job, i) ? 1U : 0U;
    }
    assert(named == 4 && named < job->BufferCount);
    assert(!__UsedByDriver(job, job->Target.Buffer));
    __ExpectNothingLeft();
    V3dProgramFinish();
}

int
main(void)
{
    __DrawsTriangleCase(V3dModelV42);
    __DrawsTriangleCase(V3dModelV71);
    __DrawsNothingCase();
    __DrawsSwappedCase();
    __DrawsWrongPlaceCase(V3dModelV42, __GpuDrawsShifted);
    __DrawsWrongPlaceCase(V3dModelV71, __GpuDrawsRowByRow);
    __JobFailsCase();
    __WaitTimesOutCase();
    __BufferFailsCase();
    __UnknownVersionCase();
    __AfterResetPrefixCase();
    __SessionJobCase(V3dModelV42);
    __SessionJobCase(V3dModelV71);
    puts("graphics v3d triangle: the triangle test program against the V3D module on V3D 4.2 and 7.1 loads the "
         "recorded job with the driver's addresses, names every buffer in the right mode, reports PASS for the "
         "drawn triangle and the right failure for an untouched, swapped, moved or untiled target, a failed job, "
         "a wait that timed out, a failed buffer and an unknown version, sends it as a session job with uses "
         "only on its named buffers, and leaves nothing behind");
    return 0;
}
