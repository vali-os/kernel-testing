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
 * V3D board test, the triangle test: the steps.
 *
 * The order of the steps, and why:
 * 1. Describe the device, open a session and describe the GPU, as the clear
 *    test does (test_run.h).
 * 2. Pick the recorded job of the GPU version and check its table. A table
 *    the program cannot load or read stops the test here, before anything is
 *    created.
 * 3. Create a context, then one buffer for each buffer of the job with its
 *    recorded size, and map each for the GPU. The loader needs the GPU
 *    addresses of all of them before it writes the first one, because any
 *    buffer may hold the address of any other.
 * 4. Write every buffer that has recorded bytes or address fields through a
 *    client view: the recorded bytes, zeros up to its size, and the GPU
 *    addresses in the address fields. CPU access ends before the job is
 *    submitted, as in the clear test. The other buffers (the target, the
 *    tile allocation and the tile state in the recorded jobs) are left as
 *    the service created them, all zero, which is what Mesa's held. They
 *    get no view then, so the target can still get its read only view: a
 *    buffer has one view, with one access.
 * 5. Submit one job with a binning list and a render list. A list job names
 *    every buffer: the lists and the other data with Read, the tile
 *    allocation, the tile state and the target with Write, as the rules of
 *    the V3D extension ask (modules/graphics/v3d/README.md). A session job
 *    names none. The GPU then reads the shaders, the vertices and the
 *    uniforms, and writes the target, through mappings the job never named,
 *    so nothing but uncached storage keeps the CPU's and the GPU's view of
 *    them the same.
 * 6. Wait for the job with a deadline, and check its result.
 * 7. Read the target back through a client view, log its picture and check
 *    it (triangle_image.h).
 * The release then lets go of every object in reverse order of creation.
 */

#include <ddk/utils.h>
#include <stdio.h>
#include <string.h>

#include "triangle.h"
#include "test_views.h"


// A run holds the session, the context, a buffer and a mapping for each
// buffer of the job, and the completion.
_Static_assert(3U + 2U * V3D_TRIANGLE_MAX_BUFFERS <= V3D_TEST_MAX_HELD,
               "V3D_TEST_MAX_HELD has no room for the largest triangle job");

// Longest line of the picture: one character for each 4 pixels of the
// widest target, and the end.
#define V3D_TRIANGLE_LINE_BYTES (V3D_TRIANGLE_MAX_SIDE / V3D_TRIANGLE_PICTURE_STEP + 1U)

/**
 * @brief The name of a buffer of the job in the output: its role, and for
 * other data its number in the job, for example "data 3".
 */
static void
__BufferName(
    _In_  const struct V3dTriangle* triangle,
    _In_  uint32_t                  index,
    _Out_ char*                     name,
    _In_  size_t                    size)
{
    enum V3dTriangleRole role = triangle->Job->Buffers[index].Role;

    if (role == V3dTriangleRoleOtherData) {
        snprintf(name, size, "data %u", index);
    } else {
        snprintf(name, size, "%s", V3dTriangleRoleName(role));
    }
}

static oserr_t
__VersionStep(
    _In_ struct V3dTriangle* triangle)
{
    const struct ctt_graphicsv3dinfo* gpu = &triangle->Run.Gpu;
    char                              reason[V3D_TRIANGLE_REASON_BYTES];
    uint32_t                          version;
    oserr_t                           status;

    version = V3dTestVersionFromIdentity(gpu->Core0Ident0, gpu->Core0Ident1);
    triangle->Job = V3dTriangleJobFor(version);
    if (triangle->Job == NULL) {
        V3dTestFail(&triangle->Run.Result, V3dTestStepVersion, OS_ENOTSUPPORTED,
                    "V3D %u.%u is neither 4.2 nor 7.1, no job was recorded for it",
                    (gpu->Core0Ident0 >> 24) & 0xFFU, gpu->Core0Ident1 & 0xFU);
        return OS_ENOTSUPPORTED;
    }
    status = V3dTriangleCheck(triangle->Job, reason, sizeof(reason));
    if (status != OS_EOK) {
        V3dTestFail(&triangle->Run.Result, V3dTestStepVersion, status, "the job of V3D %u.%u is not usable: %s",
                    version / 10U, version % 10U, reason);
        return status;
    }
    NOTICE("%s: version: ok, the job Mesa made for V3D %u.%u: %u buffers, %u address fields", triangle->Run.Result.Prefix,
           version / 10U, version % 10U, triangle->Job->BufferCount, triangle->Job->AddressCount);
    return OS_EOK;
}

static oserr_t
__CreateContextStep(
    _In_ struct V3dTriangle* triangle)
{
    return V3dTestCreateContext(&triangle->Run);
}

static oserr_t
__CreateBuffersStep(
    _In_ struct V3dTriangle* triangle)
{
    const struct V3dTriangleJob* job = triangle->Job;
    char                         name[V3D_TEST_NAME_BYTES];
    uint64_t                     bytes = 0;
    oserr_t                      status;
    uint32_t                     i;

    for (i = 0; i < job->BufferCount; i++) {
        __BufferName(triangle, i, name, sizeof(name));
        status = V3dTestCreateBuffer(&triangle->Run, job->Buffers[i].Size, name, &triangle->Buffers[i]);
        if (status != OS_EOK) {
            return status;
        }
        triangle->BufferCount++;
        bytes += job->Buffers[i].Size;
    }
    NOTICE("%s: create-buffers: ok, %u buffers, %llu bytes", triangle->Run.Result.Prefix, job->BufferCount,
           (unsigned long long)bytes);
    return OS_EOK;
}

static oserr_t
__MapBuffersStep(
    _In_ struct V3dTriangle* triangle)
{
    const struct V3dTriangleJob* job = triangle->Job;
    char                         name[V3D_TEST_NAME_BYTES];
    oserr_t                      status;
    uint32_t                     i;

    for (i = 0; i < job->BufferCount; i++) {
        __BufferName(triangle, i, name, sizeof(name));
        status = V3dTestCreateMapping(&triangle->Run, &triangle->Buffers[i], job->Buffers[i].Size, name,
                                      &triangle->Mappings[i], &triangle->Addresses[i]);
        if (status != OS_EOK) {
            return status;
        }
        triangle->MappingCount++;
        NOTICE("%s: map-buffers: buffer %u (%s, %u bytes) at GPU address 0x%08x", triangle->Run.Result.Prefix, i,
               V3dTriangleRoleName(job->Buffers[i].Role), job->Buffers[i].Size, triangle->Addresses[i]);
    }
    NOTICE("%s: map-buffers: ok", triangle->Run.Result.Prefix);
    return OS_EOK;
}

/**
 * The buffer that __LoadBuffer writes.
 * Triangle: The run.
 * Index: The buffer of the job.
 */
struct __LoadContext {
    struct V3dTriangle* Triangle;
    uint32_t            Index;
};

/** Loads one buffer of the job into its mapped view. Runs inside CPU write access. */
static oserr_t
__LoadBuffer(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    struct __LoadContext* load = context;
    struct V3dTriangle*   triangle = load->Triangle;
    uint32_t              fields;
    oserr_t               status;

    status = V3dTriangleLoadBuffer(triangle->Job, load->Index, triangle->Addresses, bytes, length, &fields);
    if (status != OS_EOK) {
        V3dTestFail(&triangle->Run.Result, V3dTestStepWriteBuffers, status, "loading buffer %u failed: %u",
                    load->Index, status);
        return status;
    }
    triangle->FieldsSet += fields;
    return OS_EOK;
}

static oserr_t
__WriteBuffersStep(
    _In_ struct V3dTriangle* triangle)
{
    const struct V3dTriangleJob* job = triangle->Job;
    struct __LoadContext         load = { triangle, 0 };
    char                         name[V3D_TEST_NAME_BYTES];
    uint32_t                     written = 0;
    oserr_t                      status;

    for (load.Index = 0; load.Index < job->BufferCount; load.Index++) {
        if (!V3dTriangleBufferHasContent(job, load.Index)) {
            continue;
        }
        __BufferName(triangle, load.Index, name, sizeof(name));
        status = V3dTestWriteBuffer(&triangle->Run, V3dTestStepWriteBuffers, &triangle->Buffers[load.Index], name,
                                    job->Buffers[load.Index].Size, __LoadBuffer, &load);
        if (status != OS_EOK) {
            return status;
        }
        written++;
    }
    NOTICE("%s: write-buffers: ok, %u of %u buffers written, %u address fields set, the others stay "
           "zero as created", triangle->Run.Result.Prefix, written, job->BufferCount, triangle->FieldsSet);
    return OS_EOK;
}

/** The accesses of the job and the job itself. */
struct __TriangleJob {
    struct ctt_graphicsv3daccess      Accesses[V3D_TRIANGLE_MAX_BUFFERS];
    struct ctt_graphicsv3dcommandlist Commands;
};

static void
__Position(
    _In_  const struct V3dTriangle*         triangle,
    _In_  const struct V3dTrianglePosition* position,
    _Out_ struct ctt_graphicsv3dposition*   positionOut)
{
    positionOut->Mapping = triangle->Mappings[position->Buffer];
    positionOut->Offset = position->Offset;
}

static void
__Range(
    _In_  const struct V3dTriangle*       triangle,
    _In_  const struct V3dTriangleRange*  range,
    _Out_ struct ctt_graphicsmappingrange* rangeOut)
{
    rangeOut->Mapping = triangle->Mappings[range->Buffer];
    rangeOut->Offset = range->Offset;
    rangeOut->Length = range->Length;
}

/** The GPU address of a place in a buffer of the job, for the output. */
static uint32_t
__AddressOf(
    _In_ const struct V3dTriangle* triangle,
    _In_ uint32_t                  buffer,
    _In_ uint32_t                  offset)
{
    return triangle->Addresses[buffer] + offset;
}

/**
 * @brief Fills in the job from the table: both lists, both tile ranges, and
 * an access for every buffer with the mode of its role. A session run then
 * drops the accesses and sets the session job flag (V3dTestSetJobForm).
 */
static void
__BuildJob(
    _In_  const struct V3dTriangle* triangle,
    _Out_ struct __TriangleJob*     jobOut)
{
    const struct V3dTriangleJob* job = triangle->Job;
    uint32_t                     i;

    memset(jobOut, 0, sizeof(*jobOut));
    for (i = 0; i < job->BufferCount; i++) {
        jobOut->Accesses[i].Mapping = triangle->Mappings[i];
        jobOut->Accesses[i].Mode = V3dTriangleAccessMode(job->Buffers[i].Role);
    }
    __Position(triangle, &job->BinningStart, &jobOut->Commands.BinningStart);
    __Position(triangle, &job->BinningEnd, &jobOut->Commands.BinningEnd);
    __Position(triangle, &job->RenderingStart, &jobOut->Commands.RenderingStart);
    __Position(triangle, &job->RenderingEnd, &jobOut->Commands.RenderingEnd);
    __Range(triangle, &job->TileAllocation, &jobOut->Commands.TileAllocation);
    __Range(triangle, &job->TileState, &jobOut->Commands.TileState);
    jobOut->Commands.Accesses = jobOut->Accesses;
    jobOut->Commands.Accesses_count = job->BufferCount;
    V3dTestSetJobForm(&triangle->Run, &jobOut->Commands);
}

static oserr_t
__SubmitStep(
    _In_ struct V3dTriangle* triangle)
{
    const struct V3dTriangleJob* job = triangle->Job;
    struct __TriangleJob         submitted;
    oserr_t                      status;

    __BuildJob(triangle, &submitted);
    status = V3dTestSubmit(&triangle->Run, &submitted.Commands);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: submit: ok, binning list 0x%08x to 0x%08x, render list 0x%08x to 0x%08x", triangle->Run.Result.Prefix,
           __AddressOf(triangle, job->BinningStart.Buffer, job->BinningStart.Offset),
           __AddressOf(triangle, job->BinningEnd.Buffer, job->BinningEnd.Offset),
           __AddressOf(triangle, job->RenderingStart.Buffer, job->RenderingStart.Offset),
           __AddressOf(triangle, job->RenderingEnd.Buffer, job->RenderingEnd.Offset));
    NOTICE("%s: submit: tile allocation 0x%08x (%u bytes), tile state 0x%08x (%u bytes)", triangle->Run.Result.Prefix,
           __AddressOf(triangle, job->TileAllocation.Buffer, job->TileAllocation.Offset),
           job->TileAllocation.Length, __AddressOf(triangle, job->TileState.Buffer, job->TileState.Offset),
           job->TileState.Length);
    if (triangle->Run.Form == V3dTestJobFormSession) {
        NOTICE("%s: submit: sent as a session job, which names none of the %u buffers", triangle->Run.Result.Prefix,
               job->BufferCount);
    }
    return OS_EOK;
}

static oserr_t
__WaitStep(
    _In_ struct V3dTriangle* triangle)
{
    return V3dTestWait(&triangle->Run);
}

// The triangle colour with red and blue swapped, which a wrong channel order
// in the store would give.
static uint32_t
__Swapped(
    _In_ uint32_t color)
{
    return (color & 0xFF00FF00U) | ((color & 0xFFU) << 16) | ((color >> 16) & 0xFFU);
}

/**
 * @brief Logs the picture of the target and checks it. The picture comes
 * first, so a board log shows what the GPU drew also when the check fails.
 * Runs inside CPU read access of the target.
 */
static oserr_t
__Compare(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    struct V3dTriangle*          triangle = context;
    const struct V3dTriangleJob* job = triangle->Job;
    struct V3dTriangleOutcome*   outcome = &triangle->Outcome;
    char                         text[V3D_TRIANGLE_LINE_BYTES];
    uint32_t                     line;
    (void)length;

    NOTICE("%s: compare: the target, '#' triangle 0x%08x, '.' clear 0x%08x, '?' other, top line first",
           triangle->Run.Result.Prefix, job->TriangleColor, job->ClearColor);
    for (line = 0; line < job->Target.Height / V3D_TRIANGLE_PICTURE_STEP; line++) {
        V3dTrianglePictureLine(job, bytes, line, text, sizeof(text));
        NOTICE("%s: picture: %s", triangle->Run.Result.Prefix, text);
    }

    V3dTriangleCompare(job, bytes, outcome);
    if (outcome->Mismatches != 0) {
        V3dTestFail(&triangle->Run.Result, V3dTestStepCompare, OS_EOK,
                    "%u of %u pixels differ, the first at (%u,%u) holds 0x%08x, expected 0x%08x%s",
                    outcome->Mismatches, outcome->Inside + outcome->Outside, outcome->FirstX, outcome->FirstY,
                    outcome->FirstValue, outcome->FirstExpected,
                    outcome->FirstValue == __Swapped(outcome->FirstExpected) ? " (red and blue swapped)" : "");
        return OS_EUNKNOWN;
    }
    NOTICE("%s: compare: ok, %u pixels inside hold 0x%08x, %u outside hold 0x%08x", triangle->Run.Result.Prefix,
           outcome->Inside, job->TriangleColor, outcome->Outside, job->ClearColor);
    return OS_EOK;
}

static oserr_t
__ReadBackStep(
    _In_ struct V3dTriangle* triangle)
{
    const struct V3dTriangleJob* job = triangle->Job;

    return V3dTestReadBuffer(&triangle->Run, &triangle->Buffers[job->Target.Buffer], "render target",
                             job->Buffers[job->Target.Buffer].Size, __Compare, triangle);
}

/**
 * @brief Runs the steps in order until one fails. A failed step has recorded
 * itself in the result.
 */
static void
__RunSteps(
    _In_ struct V3dTriangle* triangle)
{
    oserr_t (*steps[])(struct V3dTriangle*) = {
        __VersionStep,
        __CreateContextStep,
        __CreateBuffersStep,
        __MapBuffersStep,
        __WriteBuffersStep,
        __SubmitStep,
        __WaitStep,
        __ReadBackStep
    };
    size_t i;

    if (V3dTestOpen(&triangle->Run) != OS_EOK) {
        return;
    }
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (steps[i](triangle) != OS_EOK) {
            return;
        }
    }
    triangle->Run.Result.Verdict = V3dTestPassed;
}

void
V3dTriangleRun(
    _Out_ struct V3dTriangle*            triangle,
    _In_  const char*                    prefix,
    _In_  enum V3dTestJobForm            form,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    memset(triangle, 0, sizeof(*triangle));
    V3dTestRunInit(&triangle->Run, prefix, transport, waitNs);
    triangle->Run.Form = form;

    __RunSteps(triangle);
    V3dTestReleaseAll(&triangle->Run);
}
