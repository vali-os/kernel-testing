/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The lists of the clear test of the V3D board test, packed with Mesa's
 * packer. Built once with V3D_VERSION 42 and once with 71 (see
 * CMakeLists.txt). The packet order and
 * the values follow Mesa's render list (v3dX(emit_rcl) in
 * src/gallium/drivers/v3d/v3dx_rcl.c) for one 8 bit RGBA target without
 * depth, with the parts that read the binner's tile lists left out, as
 * testing/target/v3dtest/render_list.c describes.
 *
 * Mesa's packer writes a GPU address through the hooks below. Here an
 * address is a plain 32 bit value and nothing records relocations.
 */
#include "v3d_clear_mesa.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define __gen_user_data            void
#define __gen_address_type         uint32_t
#define __gen_address_offset(addr) (*(addr))
#define __gen_emit_reloc(data, addr) \
    do {                             \
        (void)(data);                \
        (void)(addr);                \
    } while (0)

#include "broadcom/common/v3d_limits.h"
#include "broadcom/common/v3d_macros.h"
#include "cle/v3dx_pack.h"

/** Pack one packet at cursor with Mesa's defaults and the given fields, and move the cursor past it. */
#define PACK(cursor, packet, ...)                                           \
    do {                                                                    \
        struct V3DX(packet) values = { V3DX(packet##_header), __VA_ARGS__ }; \
        V3DX(packet##_pack)(NULL, (cursor), &values);                       \
        (cursor) += V3DX(packet##_length);                                  \
    } while (0)

// Mesa's tile size for one 32 bit render target without multisampling, on
// both versions (v3d_choose_tile_size), and its log2 form for 7.1
// (log2_tile_size: 8 pixels is 0, so 64 is 3).
#define TILE_PIXELS      64U
#define LOG2_TILE_PIXELS 3U

static void
__Clear(
    uint8_t** cursor)
{
#if V3D_VERSION == 42
    PACK(*cursor, CLEAR_TILE_BUFFERS, .clear_z_stencil_buffer = true, .clear_all_render_targets = true);
#else
    PACK(*cursor, CLEAR_RENDER_TARGETS, );
#endif
}

static uint32_t
__TileList(
    const struct V3dClearMesaFrame* frame,
    uint8_t*                        bytes)
{
    uint8_t* start = &bytes[frame->TileListOffset];
    uint8_t* cursor = start;

    PACK(cursor, TILE_COORDINATES_IMPLICIT, );
    PACK(cursor, END_OF_LOADS, );
    PACK(cursor, STORE_TILE_BUFFER_GENERAL,
         .buffer_to_store = RENDER_TARGET_0,
         .address = frame->TargetAddress,
         .clear_buffer_being_stored = false,
         .output_image_format = V3D_OUTPUT_IMAGE_FORMAT_RGBA8,
         .r_b_swap = false,
         .memory_format = V3D_MEMORY_FORMAT_RASTER,
         .height_in_ub_or_stride = frame->RowBytes,
         .decimate_mode = V3D_DECIMATE_MODE_SAMPLE_0);
    __Clear(&cursor);
    PACK(cursor, END_OF_TILE_MARKER, );
    PACK(cursor, RETURN_FROM_SUB_LIST, );
    return (uint32_t)(cursor - start);
}

static uint32_t
__RenderList(
    const struct V3dClearMesaFrame* frame,
    uint8_t*                        bytes,
    uint32_t                        tileListLength)
{
    uint8_t* start = &bytes[frame->RenderListOffset];
    uint8_t* cursor = start;
    uint32_t tileListStart = frame->ListAddress + frame->TileListOffset;
    uint32_t run;
    int      i;

    PACK(cursor, TILE_RENDERING_MODE_CFG_COMMON,
         .early_z_disable = true,
         .early_depth_stencil_clear = false,
         .image_width_pixels = frame->Width,
         .image_height_pixels = frame->Height,
         .number_of_render_targets = 1,
         .multisample_mode_4x = false,
         .double_buffer_in_non_ms_mode = false,
#if V3D_VERSION == 42
         .maximum_bpp_of_all_render_targets = V3D_INTERNAL_BPP_32
#else
         .log2_tile_width = LOG2_TILE_PIXELS,
         .log2_tile_height = LOG2_TILE_PIXELS
#endif
    );

#if V3D_VERSION == 42
    PACK(cursor, TILE_RENDERING_MODE_CFG_CLEAR_COLORS_PART1,
         .clear_color_low_32_bits = frame->Color,
         .clear_color_next_24_bits = 0,
         .render_target_number = 0);
    PACK(cursor, TILE_RENDERING_MODE_CFG_COLOR,
         .render_target_0_internal_bpp = V3D_INTERNAL_BPP_32,
         .render_target_0_internal_type = V3D_INTERNAL_TYPE_8,
         .render_target_0_clamp = V3D_RENDER_TARGET_CLAMP_NONE);
#else
    // v3d_compute_rt_row_row_stride_128_bits: tile width times the 32 bit
    // words of a pixel, halved.
    PACK(cursor, TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1,
         .clear_color_low_bits = frame->Color,
         .internal_bpp = V3D_INTERNAL_BPP_32,
         .internal_type_and_clamping = V3D_RENDER_TARGET_TYPE_CLAMP_8,
         .stride = (TILE_PIXELS * 1U) / 2U,
         .base_address = 0,
         .render_target_number = 0);
#endif
    PACK(cursor, TILE_RENDERING_MODE_CFG_ZS_CLEAR_VALUES, .z_clear_value = 1.0f, .stencil_clear_value = 0);

    PACK(cursor, TILE_LIST_INITIAL_BLOCK_SIZE,
         .use_auto_chained_tile_lists = true,
         .size_of_first_block_in_chained_tile_lists = V3D_TILE_ALLOC_INITIAL_BLOCK_SIZE_ENUM);
    PACK(cursor, MULTICORE_RENDERING_TILE_LIST_SET_BASE,
         .address = frame->ListAddress + frame->TileListBaseOffset);
    PACK(cursor, MULTICORE_RENDERING_SUPERTILE_CFG,
         .number_of_bin_tile_lists = 1,
         .total_frame_width_in_tiles = frame->Width / TILE_PIXELS,
         .total_frame_height_in_tiles = frame->Height / TILE_PIXELS,
         .supertile_width_in_tiles = 1,
         .supertile_height_in_tiles = 1,
         .total_frame_width_in_supertiles = 1,
         .total_frame_height_in_supertiles = 1);

    PACK(cursor, TILE_COORDINATES, .tile_column_number = 0, .tile_row_number = 0);
    for (i = 0; i < 2; i++) {
        if (i > 0) {
            PACK(cursor, TILE_COORDINATES, );
        }
        PACK(cursor, END_OF_LOADS, );
        PACK(cursor, STORE_TILE_BUFFER_GENERAL, .buffer_to_store = NONE);
        if (i == 0) {
            __Clear(&cursor);
        }
        PACK(cursor, END_OF_TILE_MARKER, );
    }
    PACK(cursor, FLUSH_VCD_CACHE, );

    PACK(cursor, START_ADDRESS_OF_GENERIC_TILE_LIST,
         .start = tileListStart,
         .end = tileListStart + tileListLength);
    for (run = 0; run < frame->SupertileRuns; run++) {
        PACK(cursor, SUPERTILE_COORDINATES, .column_number_in_supertiles = 0, .row_number_in_supertiles = 0);
    }
    PACK(cursor, END_OF_RENDERING, );
    return (uint32_t)(cursor - start);
}

void
v3dX(clear_mesa_pack)(
    const struct V3dClearMesaFrame* frame,
    uint8_t*                        bytes,
    uint32_t*                       renderLengthOut,
    uint32_t*                       tileListLengthOut)
{
    *tileListLengthOut = __TileList(frame, bytes);
    *renderLengthOut = __RenderList(frame, bytes, *tileListLengthOut);
}

void
v3dX(clear_mesa_pack_nops)(
    uint8_t* bytes,
    uint32_t count)
{
    uint8_t* cursor = bytes;
    uint32_t i;

    for (i = 0; i < count; i++) {
        PACK(cursor, NOP, );
    }
}
