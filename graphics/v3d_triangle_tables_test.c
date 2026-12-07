/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The tables of the triangle test of the V3D board test
 * (testing/target/v3dtest/triangle_job_v42.c and triangle_job_v71.c) as they
 * are checked in, the check of a table (V3dTriangleCheck) and the loader
 * (V3dTriangleLoadBuffer). Needs no Mesa build.
 *
 * The tables as checked in, checked here apart from V3dTriangleCheck:
 * - both versions are there and are found by their version, and nothing is
 *   found for another one,
 * - every address field lies inside its buffer and names a buffer of the
 *   job, at most just past its end, and the fields that the board run needs
 *   are named: the target store, the generic tile list and the shader record,
 * - the list positions lie inside the lists, with room behind each end for
 *   the GPU's read ahead (256 bytes on V3D 4.2, 1024 on 7.1),
 * - the sizes fit the limits the V3D module gives the service: the largest
 *   buffer, the bytes of a session, the buffers of a session and the
 *   accesses of a job,
 * - the tile state is the rest of its buffer, as Mesa's device layer for
 *   Vali sends it, and the target layout is one the program reads.
 * Then each rule of V3dTriangleCheck is broken once on a copy of a table,
 * and the copy must be refused with the right error. Last, the loader: after
 * loading every buffer with GPU addresses that differ from buffer to
 * buffer, every address field holds its target's address plus its offset,
 * every other byte is the recorded byte or zero, and a wrong index or a
 * short buffer is refused with nothing written. Also where the check of the
 * drawn target places pixels against the triangle (V3dTrianglePlaceOf), at
 * and around the margin of 2 pixels.
 */
#include "device.h"
#include <triangle_image.h>
#include <triangle_load.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The GPU's read ahead behind the end of a list (Mesa's cle_readahead in
// src/broadcom/common/v3d_device_info.c).
#define TEST_READAHEAD_42 256U
#define TEST_READAHEAD_71 1024U

// The largest buffer of the tables, for the loader's output.
#define TEST_LOAD_BYTES (32U * 1024U)

/////////////////////////////////////////////////////////////////////////////
// The tables as checked in.

/** The one address field with Mesa's name name. */
static const struct V3dTriangleAddress*
__FieldNamed(
    _In_ const struct V3dTriangleJob* job,
    _In_ const char*                  name)
{
    const struct V3dTriangleAddress* found = NULL;
    uint32_t                         i;

    for (i = 0; i < job->AddressCount; i++) {
        if (strcmp(job->Addresses[i].Name, name) == 0) {
            assert(found == NULL);
            found = &job->Addresses[i];
        }
    }
    if (found == NULL) {
        fprintf(stderr, "V3D %u: no address field %s\n", job->Version, name);
        assert(0 && "an address field is missing");
    }
    return found;
}

/** The only buffer of a role. */
static uint32_t
__BufferOf(
    _In_ const struct V3dTriangleJob* job,
    _In_ enum V3dTriangleRole         role)
{
    uint32_t found = job->BufferCount;
    uint32_t i;

    for (i = 0; i < job->BufferCount; i++) {
        if (job->Buffers[i].Role == role) {
            assert(found == job->BufferCount);
            found = i;
        }
    }
    assert(found < job->BufferCount);
    return found;
}

static void
__ExpectListInside(
    _In_ const struct V3dTriangleJob*      job,
    _In_ const struct V3dTrianglePosition* start,
    _In_ const struct V3dTrianglePosition* end,
    _In_ enum V3dTriangleRole              role,
    _In_ uint32_t                          readahead)
{
    assert(start->Buffer == __BufferOf(job, role));
    assert(end->Buffer == start->Buffer);
    assert(start->Offset < end->Offset);
    assert(end->Offset + readahead <= job->Buffers[end->Buffer].Size);
}

static void
__ExpectTableAsCheckedIn(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     version)
{
    const struct V3dTriangleAddress* start;
    const struct V3dTriangleAddress* end;
    const struct V3dTriangleAddress* store;
    const struct V3dTriangleAddress* shader;
    char                             reason[V3D_TRIANGLE_REASON_BYTES];
    uint64_t                         bytes = 0;
    uint32_t                         target = __BufferOf(job, V3dTriangleRoleRenderTarget);
    uint32_t                         i;

    assert(job->Version == version);
    assert(V3dTriangleJobFor(version) == job);
    assert(V3dTriangleCheck(job, reason, sizeof(reason)) == OS_EOK);

    assert(job->BufferCount <= V3D_MAX_JOB_ACCESSES && job->BufferCount <= V3D_MAX_BUFFERS);
    for (i = 0; i < job->BufferCount; i++) {
        assert(job->Buffers[i].Size != 0 && job->Buffers[i].Size <= V3D_MAX_BUFFER_BYTES);
        assert(job->Buffers[i].Size <= TEST_LOAD_BYTES);
        bytes += job->Buffers[i].Size;
    }
    assert(bytes <= V3D_MAX_SESSION_BYTES);

    for (i = 0; i < job->AddressCount; i++) {
        const struct V3dTriangleAddress* field = &job->Addresses[i];

        assert(field->Buffer < job->BufferCount && field->Offset + 4U <= job->Buffers[field->Buffer].Size);
        assert(field->Target < job->BufferCount && field->TargetOffset <= job->Buffers[field->Target].Size);
        assert(field->Name != NULL && field->Name[0] != '\0');
    }
    // The fields the board run depends on most. The render list names the
    // generic tile list by its start and end, and the tile list base in the
    // tile allocation. The generic tile list stores into the target's first
    // byte. The binning list names the shader record.
    start = __FieldNamed(job, "GENERIC_TILE_LIST.start");
    end = __FieldNamed(job, "GENERIC_TILE_LIST.end");
    assert(start->Buffer == __BufferOf(job, V3dTriangleRoleRenderList) && end->Buffer == start->Buffer);
    assert(job->Buffers[start->Target].Role == V3dTriangleRoleOtherData && end->Target == start->Target);
    assert(start->TargetOffset < end->TargetOffset);
    store = __FieldNamed(job, "STORE.Address");
    assert(store->Buffer == start->Target && store->Target == target && store->TargetOffset == job->Target.Offset);
    assert(store->Offset >= start->TargetOffset && store->Offset + 4U <= end->TargetOffset);
    assert(__FieldNamed(job, "MULTICORE_RENDERING_TILE_LIST_BASE.address")->Target ==
           __BufferOf(job, V3dTriangleRoleTileAllocation));
    shader = __FieldNamed(job, "GL_SHADER.address");
    assert(shader->Buffer == __BufferOf(job, V3dTriangleRoleBinningList));
    assert(job->Buffers[shader->Target].Role == V3dTriangleRoleOtherData);

    __ExpectListInside(job, &job->BinningStart, &job->BinningEnd, V3dTriangleRoleBinningList,
                       version == 42 ? TEST_READAHEAD_42 : TEST_READAHEAD_71);
    __ExpectListInside(job, &job->RenderingStart, &job->RenderingEnd, V3dTriangleRoleRenderList,
                       version == 42 ? TEST_READAHEAD_42 : TEST_READAHEAD_71);
    assert(job->TileAllocation.Buffer == __BufferOf(job, V3dTriangleRoleTileAllocation));
    assert(job->TileState.Buffer == __BufferOf(job, V3dTriangleRoleTileState));
    assert(job->TileState.Offset + job->TileState.Length == job->Buffers[job->TileState.Buffer].Size);
    assert(job->Target.Buffer == target && job->Target.Tiling == V3dTriangleTilingUifNoXor);
    assert(job->Target.Width == 64 && job->Target.Height == 64 && job->Target.BytesPerPixel == 4);
    printf("V3D %u.%u: %u buffers, %u address fields, %llu bytes, the table as checked in is usable\n",
           version / 10U, version % 10U, job->BufferCount, job->AddressCount, (unsigned long long)bytes);
}

/////////////////////////////////////////////////////////////////////////////
// The rules of V3dTriangleCheck, each broken on a copy.

/**
 * A copy of a table whose parts can be changed.
 */
static struct {
    struct V3dTriangleJob     Job;
    struct V3dTriangleBuffer  Buffers[V3D_TRIANGLE_MAX_BUFFERS + 1];
    struct V3dTriangleAddress Addresses[64];
} g_copy;

/**
 * Copies a table. The entries of Buffers past the job's own hold copies of
 * its first buffer, so a rule that looks past the job's buffers finds a
 * buffer that keeps every other rule, and only its own rule can refuse.
 */
static struct V3dTriangleJob*
__Copy(
    _In_ const struct V3dTriangleJob* job)
{
    uint32_t i;

    assert(job->AddressCount <= sizeof(g_copy.Addresses) / sizeof(g_copy.Addresses[0]));
    g_copy.Job = *job;
    for (i = job->BufferCount; i < V3D_TRIANGLE_MAX_BUFFERS + 1; i++) {
        g_copy.Buffers[i] = job->Buffers[0];
    }
    memcpy(g_copy.Buffers, job->Buffers, job->BufferCount * sizeof(job->Buffers[0]));
    memcpy(g_copy.Addresses, job->Addresses, job->AddressCount * sizeof(job->Addresses[0]));
    g_copy.Job.Buffers = g_copy.Buffers;
    g_copy.Job.Addresses = g_copy.Addresses;
    return &g_copy.Job;
}

static void
__ExpectRefused(
    _In_ const char* rule,
    _In_ oserr_t     expected)
{
    char    reason[V3D_TRIANGLE_REASON_BYTES] = { 0 };
    oserr_t status = V3dTriangleCheck(&g_copy.Job, reason, sizeof(reason));

    if (status != expected || reason[0] == '\0') {
        fprintf(stderr, "rule \"%s\": the check answered %u (\"%s\"), expected %u\n", rule, status, reason,
                expected);
        assert(0 && "a broken rule was not refused");
    }
    printf("  %s: refused, \"%s\"\n", rule, reason);
}

/** The first buffer of other data. */
static uint32_t
__FirstData(
    _In_ const struct V3dTriangleJob* job)
{
    uint32_t i;

    for (i = 0; i < job->BufferCount; i++) {
        if (job->Buffers[i].Role == V3dTriangleRoleOtherData) {
            return i;
        }
    }
    assert(0 && "the job has no other data");
    return 0;
}

static void
__BrokenRules(
    _In_ const struct V3dTriangleJob* job)
{
    struct V3dTriangleJob* copy;
    uint32_t               binning = __BufferOf(job, V3dTriangleRoleBinningList);
    uint32_t               render = __BufferOf(job, V3dTriangleRoleRenderList);
    uint32_t               tileAllocation = __BufferOf(job, V3dTriangleRoleTileAllocation);
    uint32_t               tileState = __BufferOf(job, V3dTriangleRoleTileState);
    uint32_t               target = __BufferOf(job, V3dTriangleRoleRenderTarget);
    uint32_t               data = __FirstData(job);
    char                   reason[V3D_TRIANGLE_REASON_BYTES];

    // An unchanged copy passes, so every refusal below comes from its change.
    copy = __Copy(job);
    assert(V3dTriangleCheck(copy, reason, sizeof(reason)) == OS_EOK);

    copy = __Copy(job);
    copy->Version = 50;
    __ExpectRefused("version 42 or 71", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->BufferCount = 0;
    __ExpectRefused("at least one buffer", OS_EINVALPARAMS);

    // 16 buffers, the 8 past the job's own copies of its first buffer.
    copy = __Copy(job);
    assert(job->Buffers[0].Role == V3dTriangleRoleOtherData);
    copy->BufferCount = V3D_TRIANGLE_MAX_BUFFERS + 1;
    __ExpectRefused("at most 15 buffers", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[data].Size = 0;
    g_copy.Buffers[data].ByteCount = 0;
    g_copy.Buffers[data].Bytes = NULL;
    __ExpectRefused("a buffer of at least one byte", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[target].Size = V3D_TRIANGLE_MAX_BUFFER_BYTES + 4096U;
    __ExpectRefused("a buffer the service can create", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[binning].ByteCount = g_copy.Buffers[binning].Size + 1U;
    __ExpectRefused("no more bytes than the size", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[binning].Bytes = NULL;
    __ExpectRefused("bytes with a count", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[tileAllocation].Bytes = g_copy.Buffers[binning].Bytes;
    __ExpectRefused("no bytes without a count", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[data].Role = (enum V3dTriangleRole)9;
    __ExpectRefused("a known role", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[data].Role = V3dTriangleRoleBinningList;
    __ExpectRefused("one binning list", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Buffers[render].Role = V3dTriangleRoleOtherData;
    __ExpectRefused("a render list", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->BinningStart.Buffer = render;
    __ExpectRefused("the binning list starts in its buffer", OS_EINVALPARAMS);

    // The end lies in another buffer, so only the start is wrong.
    copy = __Copy(job);
    copy->RenderingStart.Offset = g_copy.Buffers[render].Size;
    copy->RenderingEnd.Buffer = data;
    copy->RenderingEnd.Offset = 1;
    __ExpectRefused("a start inside its buffer", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->BinningEnd.Buffer = data;
    copy->BinningEnd.Offset = 0;
    __ExpectRefused("an end of at least 1", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->RenderingEnd.Offset = g_copy.Buffers[render].Size + 1U;
    __ExpectRefused("an end at most the size", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->BinningEnd.Buffer = job->BufferCount;
    __ExpectRefused("an end in a buffer of the job", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->RenderingStart.Offset = 0x10;
    copy->RenderingEnd.Offset = 0x10;
    __ExpectRefused("an end after its start", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->RenderingStart.Offset = 0x20;
    copy->RenderingEnd.Offset = 0x10;
    __ExpectRefused("an end not before its start", OS_EINVALPARAMS);

    // The range fits the tile state buffer, so only the role is wrong.
    copy = __Copy(job);
    copy->TileAllocation.Buffer = tileState;
    copy->TileAllocation.Length = g_copy.Buffers[tileState].Size;
    __ExpectRefused("the tile allocation in its buffer", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->TileState.Length = 0;
    __ExpectRefused("a tile state that is not empty", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->TileAllocation.Length = g_copy.Buffers[tileAllocation].Size + 1U;
    __ExpectRefused("a tile allocation inside its buffer", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->TileState.Offset = g_copy.Buffers[copy->TileState.Buffer].Size;
    __ExpectRefused("a tile state that starts inside its buffer", OS_EINVALPARAMS);

    // The last field, so the order of the fields stays.
    copy = __Copy(job);
    g_copy.Addresses[job->AddressCount - 1].Buffer = job->BufferCount;
    __ExpectRefused("an address field in a buffer of the job", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Addresses[0].Offset = g_copy.Buffers[g_copy.Addresses[0].Buffer].Size - 3U;
    __ExpectRefused("an address field inside its buffer", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Addresses[2].Buffer = g_copy.Addresses[1].Buffer;
    g_copy.Addresses[2].Offset = g_copy.Addresses[1].Offset + 2U;
    __ExpectRefused("address fields that do not overlap", OS_EINVALPARAMS);

    // The first field lies in the binning list, the second in another
    // buffer of a higher number.
    copy = __Copy(job);
    assert(job->Addresses[0].Buffer < job->Addresses[1].Buffer);
    g_copy.Addresses[0] = job->Addresses[1];
    g_copy.Addresses[1] = job->Addresses[0];
    __ExpectRefused("address fields in order of their buffers", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Addresses[0].Target = job->BufferCount;
    __ExpectRefused("an address into a buffer of the job", OS_EINVALPARAMS);

    copy = __Copy(job);
    g_copy.Addresses[0].TargetOffset = g_copy.Buffers[g_copy.Addresses[0].Target].Size + 1U;
    __ExpectRefused("an address at most just past its target", OS_EINVALPARAMS);

    // The tile allocation is as large as the target's layout, so only the
    // role is wrong.
    copy = __Copy(job);
    assert(g_copy.Buffers[tileAllocation].Size >= 16384U);
    copy->Target.Buffer = tileAllocation;
    __ExpectRefused("the target in its buffer", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->Target.Tiling = V3dTriangleTilingUifXor;
    __ExpectRefused("a target stored as UIF without XOR", OS_ENOTSUPPORTED);

    copy = __Copy(job);
    copy->Target.Tiling = V3dTriangleTilingRaster;
    __ExpectRefused("a target that is not raster", OS_ENOTSUPPORTED);

    copy = __Copy(job);
    copy->Target.Width = 62;
    __ExpectRefused("a width of whole picture blocks", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->Target.Height = V3D_TRIANGLE_MAX_SIDE + 4U;
    copy->Target.PaddedHeight = V3D_TRIANGLE_MAX_SIDE + 8U;
    __ExpectRefused("a height the picture can show", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->Target.PaddedHeight = copy->Target.Height - 8U;
    __ExpectRefused("a padded height of at least the height", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->Target.BytesPerPixel = 3;
    __ExpectRefused("a known pixel size", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->Target.Offset = g_copy.Buffers[target].Size - 4096U;
    __ExpectRefused("a target layout that fits its buffer", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->Corners[2][1] = copy->Target.Height;
    __ExpectRefused("corners inside the target", OS_EINVALPARAMS);

    copy = __Copy(job);
    copy->TriangleColor = copy->ClearColor;
    __ExpectRefused("two colours that differ", OS_EINVALPARAMS);
}

/////////////////////////////////////////////////////////////////////////////
// The loader.

static uint32_t
__Word(
    _In_ const uint8_t* bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/** Whether byte offset of buffer index lies in one of its address fields. */
static bool
__InField(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     index,
    _In_ uint32_t                     offset)
{
    uint32_t i;

    for (i = 0; i < job->AddressCount; i++) {
        if (job->Addresses[i].Buffer == index && offset >= job->Addresses[i].Offset &&
            offset < job->Addresses[i].Offset + 4U) {
            return true;
        }
    }
    return false;
}

static void
__Loader(
    _In_ const struct V3dTriangleJob* job)
{
    static uint8_t bytes[TEST_LOAD_BYTES];
    uint32_t       addresses[V3D_TRIANGLE_MAX_BUFFERS];
    uint32_t       fields = 0;
    uint32_t       index;
    uint32_t       count;
    uint32_t       i;

    // Addresses that differ from buffer to buffer in every byte but the low
    // one, and differ from the recording.
    for (i = 0; i < job->BufferCount; i++) {
        addresses[i] = 0x40000000U + i * 0x01020000U + 0x00003000U;
    }

    for (index = 0; index < job->BufferCount; index++) {
        const struct V3dTriangleBuffer* buffer = &job->Buffers[index];

        memset(bytes, 0xAA, sizeof(bytes));
        assert(V3dTriangleLoadBuffer(job, index, addresses, bytes, sizeof(bytes), &count) == OS_EOK);
        fields += count;
        for (i = 0; i < job->AddressCount; i++) {
            const struct V3dTriangleAddress* field = &job->Addresses[i];

            if (field->Buffer == index) {
                assert(__Word(&bytes[field->Offset]) == addresses[field->Target] + field->TargetOffset);
            }
        }
        for (i = 0; i < buffer->Size; i++) {
            if (!__InField(job, index, i)) {
                assert(bytes[i] == (i < buffer->ByteCount ? buffer->Bytes[i] : 0));
            }
        }
        // Nothing past the buffer's size is written.
        for (i = buffer->Size; i < sizeof(bytes); i++) {
            assert(bytes[i] == 0xAA);
        }
    }
    assert(fields == job->AddressCount);

    // Only buffers with recorded bytes or address fields are written. In the
    // recorded jobs the target and the tile memory hold neither.
    assert(!V3dTriangleBufferHasContent(job, __BufferOf(job, V3dTriangleRoleRenderTarget)));
    assert(!V3dTriangleBufferHasContent(job, __BufferOf(job, V3dTriangleRoleTileAllocation)));
    assert(!V3dTriangleBufferHasContent(job, __BufferOf(job, V3dTriangleRoleTileState)));
    assert(V3dTriangleBufferHasContent(job, __BufferOf(job, V3dTriangleRoleBinningList)));
    // A buffer whose only content is an address field is written too.
    __Copy(job);
    g_copy.Buffers[job->Addresses[0].Buffer].Bytes = NULL;
    g_copy.Buffers[job->Addresses[0].Buffer].ByteCount = 0;
    assert(V3dTriangleBufferHasContent(&g_copy.Job, job->Addresses[0].Buffer));

    // A wrong index and a short buffer are refused, with nothing written.
    memset(bytes, 0xAA, sizeof(bytes));
    assert(V3dTriangleLoadBuffer(job, job->BufferCount, addresses, bytes, sizeof(bytes), &count) ==
           OS_EINVALPARAMS);
    assert(V3dTriangleLoadBuffer(job, 0, addresses, bytes, job->Buffers[0].Size - 1U, &count) == OS_EINVALPARAMS);
    for (i = 0; i < sizeof(bytes); i++) {
        assert(bytes[i] == 0xAA);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Where the check places pixels.

/**
 * The recorded triangle has its corners at (16,16), (48,16) and (32,48).
 * Its bottom edge is the row line y = 16, so the centre of pixel (32, y) lies
 * y + 0.5 - 16 pixels above it. The margin is 2 pixels: rows 18 and up lie
 * inside (2.5 pixels), rows 13 and down outside (2.5 below), and rows 14 to
 * 17 (1.5 below to 1.5 above) near the edge. The same holds for corners
 * given clockwise. Far away pixels lie outside.
 */
static void
__PlacesAgainstTheTriangle(
    _In_ const struct V3dTriangleJob* job)
{
    static struct V3dTriangleJob clockwise;

    assert(job->Corners[0][0] == 16 && job->Corners[0][1] == 16);
    assert(job->Corners[1][0] == 48 && job->Corners[1][1] == 16);
    assert(job->Corners[2][0] == 32 && job->Corners[2][1] == 48);
    clockwise = *job;
    clockwise.Corners[1][0] = job->Corners[2][0];
    clockwise.Corners[1][1] = job->Corners[2][1];
    clockwise.Corners[2][0] = job->Corners[1][0];
    clockwise.Corners[2][1] = job->Corners[1][1];

    assert(V3dTrianglePlaceOf(job, 32, 18) == V3dTriangleInside);
    assert(V3dTrianglePlaceOf(job, 32, 17) == V3dTriangleNearEdge);
    assert(V3dTrianglePlaceOf(job, 32, 14) == V3dTriangleNearEdge);
    assert(V3dTrianglePlaceOf(job, 32, 13) == V3dTriangleOutside);
    assert(V3dTrianglePlaceOf(job, 32, 30) == V3dTriangleInside);
    assert(V3dTrianglePlaceOf(job, 0, 0) == V3dTriangleOutside);
    assert(V3dTrianglePlaceOf(job, 63, 63) == V3dTriangleOutside);
    assert(V3dTrianglePlaceOf(job, 16, 40) == V3dTriangleOutside);
    assert(V3dTrianglePlaceOf(&clockwise, 32, 18) == V3dTriangleInside);
    assert(V3dTrianglePlaceOf(&clockwise, 32, 17) == V3dTriangleNearEdge);
    assert(V3dTrianglePlaceOf(&clockwise, 32, 13) == V3dTriangleOutside);
}

int
main(void)
{
    assert(V3dTriangleJobFor(0) == NULL);
    assert(V3dTriangleJobFor(50) == NULL);
    assert(V3dTriangleJobFor(33) == NULL);
    __ExpectTableAsCheckedIn(&g_v3dTriangle42, 42);
    __ExpectTableAsCheckedIn(&g_v3dTriangle71, 71);
    __BrokenRules(&g_v3dTriangle42);
    __BrokenRules(&g_v3dTriangle71);
    __Loader(&g_v3dTriangle42);
    __Loader(&g_v3dTriangle71);
    __PlacesAgainstTheTriangle(&g_v3dTriangle42);
    __PlacesAgainstTheTriangle(&g_v3dTriangle71);
    puts("graphics v3d triangle tables: the recorded jobs of V3D 4.2 and 7.1 are complete and fit the service, "
         "every broken rule of a table is refused, the loader sets exactly the address fields, and pixels are placed "
         "against the triangle with a margin of 2 pixels");
    return 0;
}
