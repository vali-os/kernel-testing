/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The hand written render lists of the clear test of the V3D board test
 * (testing/target/v3dtest/render_list.c) against Mesa's packer.
 *
 * For V3D 4.2 and 7.1, for several pairs of GPU addresses, for both clear
 * colours the program uses (the clear colour, and the second colour of the
 * write-while-busy test in session.h) and for both supertile run counts it
 * uses (once, and the many runs of the write-while-busy test's first jobs),
 * the program writes its lists and
 * v3d_clear_mesa.c packs the same packets with the same values through the
 * pack headers Mesa generates from v3d_packet.xml. The
 * whole list buffer images must be equal, byte for byte, and so must the
 * list lengths. The test also checks the version choice from the identity
 * registers (V3dTestVersionFromIdentity, which both tests of the program
 * use), and that a list is refused for an unknown version and for a list
 * buffer whose tile list base would not be a multiple of 64. The run count:
 * 0 is refused, the most runs that fit the render list part are taken on
 * each version, one more is refused with OS_EBUFFER, and nothing is written
 * past the part then.
 *
 * It also checks the hang list of the reset test (reset.h): only NOP
 * packets, equal to Mesa's packer for both versions, at the offset the
 * header names, after the whole clear list image, with room for the read
 * ahead behind it, past the read ahead of the clear lists, and written
 * without changing any other byte of the list buffer. An image too short
 * for it is refused with nothing written.
 */
#include "v3d_clear_mesa.h"
#include <render_list.h>
#include <reset.h>
#include <session.h>
#include <test_run.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// Identity registers of Mesa's drm-shim, the values of the register model
// (v3d_model.c): CORE0_IDENT0 and CORE0_IDENT1 of each version.
#define TEST_IDENT0_42 0x04443356U
#define TEST_IDENT1_42 0x81001422U
#define TEST_IDENT0_71 0x07443356U
#define TEST_IDENT1_71 0x81001441U

/** A pair of GPU addresses: the list buffer and the target. */
struct __Addresses {
    uint32_t List;
    uint32_t Target;
};

// Low addresses, addresses with every byte in use, and the highest list
// buffer and target that fit below 4 GiB.
static const struct __Addresses g_addresses[] = {
    { 0x00020000U, 0x00040000U },
    { 0x12345000U, 0x89ABC000U },
    { 0xFFFFE000U, 0xFFFFC000U }
};

// The clear colours the program writes lists for.
static const uint32_t g_colors[] = {
    V3D_CLEAR_COLOR,
    V3D_SESSION_SECOND_COLOR
};

// The supertile run counts the program writes lists for.
static const uint32_t g_runs[] = {
    V3D_CLEAR_SUPERTILE_ONCE,
    V3D_SESSION_BUSY_SUPERTILE_RUNS
};

// The render list with one supertile run, as the program and Mesa write it:
// 106 bytes on V3D 4.2 and 96 on 7.1. Each run more adds a Supertile
// Coordinates packet of 3 bytes, and the list must end at byte 2048, where
// the generic tile list starts. So the most runs are (2048 - 106) / 3 + 1 =
// 648 on 4.2 and (2048 - 96) / 3 + 1 = 651 on 7.1.
#define TEST_RENDER_BYTES_42      106U
#define TEST_RENDER_BYTES_71      96U
#define TEST_SUPERTILE_BYTES      3U
#define TEST_MOST_RUNS(oneRun)    ((V3D_CLEAR_TILE_LIST_OFFSET - (oneRun)) / TEST_SUPERTILE_BYTES + 1U)

static void
__ExpectEqual(
    _In_ enum V3dClearVersion        version,
    _In_ const struct __Addresses*   addresses,
    _In_ const struct V3dClearLists* program,
    _In_ const uint8_t*              mesa,
    _In_ uint32_t                    mesaRenderLength,
    _In_ uint32_t                    mesaTileListLength)
{
    uint32_t i;

    for (i = 0; i < V3D_CLEAR_LIST_BYTES; i++) {
        if (program->Bytes[i] != mesa[i]) {
            fprintf(stderr, "V3D %u, lists at 0x%08x, target at 0x%08x: byte %u is 0x%02x, Mesa packs 0x%02x\n",
                (uint32_t)version, addresses->List, addresses->Target, i, program->Bytes[i], mesa[i]);
            assert(0 && "the program's list differs from Mesa's");
        }
    }
    assert(program->RenderLength == mesaRenderLength);
    assert(program->TileListLength == mesaTileListLength);
}

static void
__CompareWithMesa(
    _In_ enum V3dClearVersion version)
{
    static struct V3dClearLists program;
    static uint8_t              mesa[V3D_CLEAR_LIST_BYTES];
    struct V3dClearMesaFrame    frame = {
        .Width = V3D_CLEAR_WIDTH,
        .Height = V3D_CLEAR_HEIGHT,
        .RowBytes = V3D_CLEAR_ROW_BYTES,
        .RenderListOffset = V3D_CLEAR_RENDER_LIST_OFFSET,
        .TileListOffset = V3D_CLEAR_TILE_LIST_OFFSET,
        .TileListBaseOffset = V3D_CLEAR_TILE_LIST_BASE_OFFSET
    };
    uint32_t                    renderLength;
    uint32_t                    tileListLength;
    uint32_t                    oneRun = version == V3dClearVersion42 ? TEST_RENDER_BYTES_42 : TEST_RENDER_BYTES_71;
    size_t                      i;
    size_t                      j;
    size_t                      k;

    for (k = 0; k < sizeof(g_runs) / sizeof(g_runs[0]); k++) {
        frame.SupertileRuns = g_runs[k];
        for (j = 0; j < sizeof(g_colors) / sizeof(g_colors[0]); j++) {
            frame.Color = g_colors[j];
            for (i = 0; i < sizeof(g_addresses) / sizeof(g_addresses[0]); i++) {
                frame.ListAddress = g_addresses[i].List;
                frame.TargetAddress = g_addresses[i].Target;
                assert(V3dClearBuildLists(version, frame.ListAddress, frame.TargetAddress, frame.Color,
                    frame.SupertileRuns, &program) == OS_EOK);

                memset(mesa, 0, sizeof(mesa));
                if (version == V3dClearVersion42) {
                    v3d42_clear_mesa_pack(&frame, mesa, &renderLength, &tileListLength);
                } else {
                    v3d71_clear_mesa_pack(&frame, mesa, &renderLength, &tileListLength);
                }
                __ExpectEqual(version, &g_addresses[i], &program, mesa, renderLength, tileListLength);
                assert(program.RenderLength == oneRun + (frame.SupertileRuns - 1U) * TEST_SUPERTILE_BYTES);
            }
        }
        printf("V3D %u: %u supertile runs, render list %u bytes, equal to Mesa's packer\n", (uint32_t)version,
            frame.SupertileRuns, program.RenderLength);
    }

    // The lists are not empty and stay inside their parts of the buffer.
    assert(program.RenderLength > 0);
    assert(V3D_CLEAR_RENDER_LIST_OFFSET + program.RenderLength <= V3D_CLEAR_TILE_LIST_OFFSET);
    assert(program.TileListLength > 0);
    assert(V3D_CLEAR_TILE_LIST_OFFSET + program.TileListLength <= V3D_CLEAR_TILE_LIST_BASE_OFFSET);
    printf("V3D %u: render list %u bytes, generic tile list %u bytes, equal to Mesa's packer\n", (uint32_t)version,
        program.RenderLength, program.TileListLength);
}

/**
 * A tile stored into a larger image, as the gpu-present mode of the display
 * board test does: the same lists with the image's row length in the store,
 * equal to Mesa's packer, and the row lengths the store cannot take refused.
 */
static void
__CompareStrideWithMesa(
    _In_ enum V3dClearVersion version)
{
    static const uint32_t       rows[] = { V3D_CLEAR_ROW_BYTES, 1920U * V3D_CLEAR_BYTES_PER_PIXEL,
                                           V3D_CLEAR_MAX_ROW_BYTES - 3U };
    static struct V3dClearLists program;
    static uint8_t              mesa[V3D_CLEAR_LIST_BYTES];
    struct V3dClearMesaFrame    frame = {
        .ListAddress = 0x10000U,
        .TargetAddress = 0x200000U + 412U * 7680U + 832U * 4U,
        .Width = V3D_CLEAR_WIDTH,
        .Height = V3D_CLEAR_HEIGHT,
        .Color = V3D_CLEAR_COLOR,
        .SupertileRuns = V3D_CLEAR_SUPERTILE_ONCE,
        .RenderListOffset = V3D_CLEAR_RENDER_LIST_OFFSET,
        .TileListOffset = V3D_CLEAR_TILE_LIST_OFFSET,
        .TileListBaseOffset = V3D_CLEAR_TILE_LIST_BASE_OFFSET
    };
    struct __Addresses          addresses = { frame.ListAddress, frame.TargetAddress };
    uint32_t                    renderLength;
    uint32_t                    tileListLength;
    size_t                      i;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        frame.RowBytes = rows[i];
        assert(V3dClearBuildListsWithStride(version, frame.ListAddress, frame.TargetAddress, frame.RowBytes,
            frame.Color, frame.SupertileRuns, &program) == OS_EOK);
        memset(mesa, 0, sizeof(mesa));
        if (version == V3dClearVersion42) {
            v3d42_clear_mesa_pack(&frame, mesa, &renderLength, &tileListLength);
        } else {
            v3d71_clear_mesa_pack(&frame, mesa, &renderLength, &tileListLength);
        }
        __ExpectEqual(version, &addresses, &program, mesa, renderLength, tileListLength);
    }

    // The tile does not fit a shorter row, a row of part of a pixel cannot
    // be stored, and the stride field of the store has 20 bits.
    assert(V3dClearBuildListsWithStride(version, frame.ListAddress, frame.TargetAddress, V3D_CLEAR_ROW_BYTES - 4U,
        frame.Color, frame.SupertileRuns, &program) == OS_EINVALPARAMS);
    assert(V3dClearBuildListsWithStride(version, frame.ListAddress, frame.TargetAddress, V3D_CLEAR_ROW_BYTES + 2U,
        frame.Color, frame.SupertileRuns, &program) == OS_EINVALPARAMS);
    assert(V3dClearBuildListsWithStride(version, frame.ListAddress, frame.TargetAddress, V3D_CLEAR_MAX_ROW_BYTES + 1U,
        frame.Color, frame.SupertileRuns, &program) == OS_EINVALPARAMS);
    printf("V3D %u: a tile in a larger image, row lengths up to %u bytes, equal to Mesa's packer\n",
        (uint32_t)version, V3D_CLEAR_MAX_ROW_BYTES - 3U);
}

static void
__VersionChoice(void)
{
    static struct V3dClearLists lists;

    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(TEST_IDENT0_42, TEST_IDENT1_42) == V3dClearVersion42);
    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(TEST_IDENT0_71, TEST_IDENT1_71) == V3dClearVersion71);
    // Another minor or major version, and V3D 3.3, have no list.
    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(TEST_IDENT0_42, TEST_IDENT1_71) == V3dClearVersionUnknown);
    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(TEST_IDENT0_71, TEST_IDENT1_42) == V3dClearVersionUnknown);
    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(0x03443356U, 0x81001423U) == V3dClearVersionUnknown);
    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(0, 0) == V3dClearVersionUnknown);
    // Only the version bits count.
    assert((enum V3dClearVersion)V3dTestVersionFromIdentity(0x04FFFFFFU, 0xFFFFFFF2U) == V3dClearVersion42);

    assert(V3dClearBuildLists(V3dClearVersionUnknown, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE,
           &lists) == OS_EINVALPARAMS);
    assert(V3dClearBuildLists((enum V3dClearVersion)33, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE,
           &lists) == OS_EINVALPARAMS);
    assert(V3dClearBuildLists(V3dClearVersion42, 0x10020U, 0x20000U, V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE,
           &lists) == OS_EINVALPARAMS);
    assert(V3dClearBuildLists(V3dClearVersion71, 0x10040U, 0x20000U, V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE,
           &lists) == OS_EOK);
}

/**
 * The supertile run count: none is refused, the most that fit end the render
 * list exactly inside its part, one more is refused, and then no byte past
 * the render list part is written. Also the largest count a 32 bit value
 * holds, whose bytes would overflow a 32 bit sum.
 */
static void
__SupertileRunLimits(
    _In_ enum V3dClearVersion version,
    _In_ uint32_t             oneRun)
{
    static struct V3dClearLists lists;
    uint32_t                    most = TEST_MOST_RUNS(oneRun);
    uint32_t                    i;

    assert(V3dClearBuildLists(version, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, 0, &lists) == OS_EINVALPARAMS);
    assert(V3dClearBuildLists(version, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, most, &lists) == OS_EOK);
    assert(lists.RenderLength == oneRun + (most - 1U) * TEST_SUPERTILE_BYTES);
    assert(V3D_CLEAR_RENDER_LIST_OFFSET + lists.RenderLength <= V3D_CLEAR_TILE_LIST_OFFSET);
    assert(V3D_CLEAR_RENDER_LIST_OFFSET + lists.RenderLength + TEST_SUPERTILE_BYTES > V3D_CLEAR_TILE_LIST_OFFSET);
    // The many runs of the write-while-busy test fit, and need no change of
    // the list buffer's layout.
    assert(V3D_SESSION_BUSY_SUPERTILE_RUNS <= most);

    assert(V3dClearBuildLists(version, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, most + 1U, &lists) == OS_EBUFFER);
    assert(V3dClearBuildLists(version, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, UINT32_MAX, &lists) == OS_EBUFFER);
    // The tile list part, written before the render list, ends before the
    // tile list base. Nothing lies past that.
    for (i = V3D_CLEAR_TILE_LIST_BASE_OFFSET; i < V3D_CLEAR_LIST_BYTES; i++) {
        assert(lists.Bytes[i] == 0);
    }
    printf("V3D %u: at most %u supertile runs, one more refused\n", (uint32_t)version, most);
}

/** The pattern the other bytes of the image hold. */
static uint8_t
__Pattern(
    _In_ uint32_t offset)
{
    return (uint8_t)(offset * 7U + 3U);
}

static void
__HangList(
    _In_ enum V3dClearVersion version)
{
    static struct V3dClearLists lists;
    static uint8_t              image[V3D_RESET_LIST_BYTES];
    uint8_t                     nops[V3D_RESET_HANG_LIST_BYTES];
    uint32_t                    i;

    assert(V3dClearBuildLists(version, 0x10000U, 0x20000U, V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE, &lists) ==
           OS_EOK);

    // The hang list lies after the clear image, and the read ahead of both
    // lists stays apart: the clear lists' read ahead ends before the hang
    // list, and the buffer goes on for the hang list's read ahead.
    assert(V3D_RESET_HANG_LIST_OFFSET >= V3D_CLEAR_LIST_BYTES);
    assert(V3D_CLEAR_RENDER_LIST_OFFSET + lists.RenderLength + V3D_RESET_READAHEAD_BYTES <=
           V3D_RESET_HANG_LIST_OFFSET);
    assert(V3D_CLEAR_TILE_LIST_OFFSET + lists.TileListLength + V3D_RESET_READAHEAD_BYTES <=
           V3D_RESET_HANG_LIST_OFFSET);
    assert(V3D_RESET_HANG_LIST_OFFSET + V3D_RESET_HANG_LIST_BYTES + V3D_RESET_READAHEAD_BYTES <=
           V3D_RESET_LIST_BYTES);

    // Only the hang list's bytes change, and each is a NOP packet, as Mesa
    // packs it for this version.
    memcpy(image, lists.Bytes, V3D_CLEAR_LIST_BYTES);
    for (i = V3D_CLEAR_LIST_BYTES; i < V3D_RESET_LIST_BYTES; i++) {
        image[i] = __Pattern(i);
    }
    assert(V3dResetBuildHangList(image, sizeof(image)) == OS_EOK);
    assert(memcmp(image, lists.Bytes, V3D_CLEAR_LIST_BYTES) == 0);
    if (version == V3dClearVersion42) {
        v3d42_clear_mesa_pack_nops(nops, V3D_RESET_HANG_LIST_BYTES);
    } else {
        v3d71_clear_mesa_pack_nops(nops, V3D_RESET_HANG_LIST_BYTES);
    }
    assert(memcmp(&image[V3D_RESET_HANG_LIST_OFFSET], nops, V3D_RESET_HANG_LIST_BYTES) == 0);
    for (i = V3D_CLEAR_LIST_BYTES; i < V3D_RESET_LIST_BYTES; i++) {
        bool inHangList = i >= V3D_RESET_HANG_LIST_OFFSET &&
                          i < V3D_RESET_HANG_LIST_OFFSET + V3D_RESET_HANG_LIST_BYTES;

        assert(image[i] == (inHangList ? V3D_RESET_NOP_OPCODE : __Pattern(i)));
    }

    // An image that is too short is refused, and nothing is written.
    for (i = 0; i < V3D_RESET_LIST_BYTES; i++) {
        image[i] = __Pattern(i);
    }
    assert(V3dResetBuildHangList(image, V3D_RESET_LIST_BYTES - 1U) == OS_EBUFFER);
    for (i = 0; i < V3D_RESET_LIST_BYTES; i++) {
        assert(image[i] == __Pattern(i));
    }
    printf("V3D %u: hang list of %u NOP packets at offset %u, equal to Mesa's packer\n", (uint32_t)version,
        V3D_RESET_HANG_LIST_BYTES, V3D_RESET_HANG_LIST_OFFSET);
}

int
main(void)
{
    __VersionChoice();
    __HangList(V3dClearVersion42);
    __HangList(V3dClearVersion71);
    __CompareWithMesa(V3dClearVersion42);
    __CompareWithMesa(V3dClearVersion71);
    __CompareStrideWithMesa(V3dClearVersion42);
    __CompareStrideWithMesa(V3dClearVersion71);
    __SupertileRunLimits(V3dClearVersion42, TEST_RENDER_BYTES_42);
    __SupertileRunLimits(V3dClearVersion71, TEST_RENDER_BYTES_71);
    puts("graphics v3d clear list: the program's render lists for V3D 4.2 and 7.1 equal Mesa's packer byte "
         "for byte, also with many supertile runs, the run count is checked against the room of the render list, "
         "the version choice passed, and the reset test's hang list is NOP packets after the clear lists");
    return 0;
}
