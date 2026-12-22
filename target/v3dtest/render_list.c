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
 * V3D board test, the clear test: the render list, written packet by packet.
 *
 * How a packet is laid out:
 * - Byte 0 is the opcode. The fields follow in the bytes after it.
 * - Mesa's packet description (src/broadcom/cle/v3d_packet.xml) gives each
 *   field a first bit and a size. The first bit counts from bit 0 of the
 *   byte after the opcode, in little-endian order: bit 8 is bit 0 of the
 *   second byte after the opcode, and so on. __PutBits writes a field that
 *   way. Fields that are not written stay zero.
 * - A field marked "minus one" in the description holds its value less one.
 * - Packet 121 (rendering mode configuration) has several forms. The low
 *   bits of its first byte, the sub-id, tell which form it is.
 *
 * What the lists do, in the order of Mesa's render list for one frame
 * (src/gallium/drivers/v3d/v3dx_rcl.c, v3dX(emit_rcl)):
 *   1. Rendering mode configuration: image size, one render target of 8 bit
 *      RGBA, its clear colour, the depth and stencil clear values.
 *   2. Tile list setup: the block size, the tile list base and the frame in
 *      tiles and supertiles.
 *   3. The tile buffer is cleared once, through two passes over tile (0, 0)
 *      that store nothing. The first pass clears. Mesa adds the second pass
 *      for a hardware race (GFXH-1742) when the internal type of the tile
 *      buffer changes, and this list keeps it.
 *   4. The generic tile list is named, and one supertile runs it for every
 *      tile in it. The generic tile list stores the tile buffer into the
 *      target and clears the tile buffer again for the next tile.
 *
 * The supertile can be run more than once (supertileRuns of
 * V3dClearBuildLists). Each run stores the tile buffer into the target and
 * clears it again, so the target ends with the clear colour whatever the
 * count. This only makes the job take longer on the GPU, which the
 * write-while-busy test needs (session.h). Running one tile more than once
 * in one render list is what Mesa's own list does: its two clear passes run
 * tile (0, 0) twice before the supertile runs it again, and for a target
 * with several layers v3dX(emit_rcl) calls emit_render_layer once for each
 * layer, which emits the Supertile Coordinates packets again. Mesa emits a
 * tile list base and a supertile configuration in front of each layer
 * (emit_render_layer), and this list does not. A Compute Module 5 (V3D 7.1)
 * ran 600 Supertile Coordinates packets in a row with no new configuration
 * in between on 2026-12-13. Whether V3D 4.2 accepts them is only known after
 * a board run.
 *
 * Where it differs from Mesa: the job has no binning list. Mesa always bins,
 * and its generic tile list branches to the tile list the binner wrote for
 * the tile ("Branch to Implicit Tile List"), with two packets in front that
 * set up the reading of that list (Prim List Format, Set InstanceID). There
 * are no primitives to draw here, so those three packets are left out. The
 * tile list base still points at a zeroed part of the list buffer, so the
 * configuration is the same as Mesa's, but nothing reads it. Which of these
 * differences the hardware accepts is only known after a board run.
 *
 * Tile size: Mesa picks it from the render targets (v3d_choose_tile_size in
 * src/broadcom/common/v3d_util.c). One 32 bit render target without
 * multisampling gets 64 by 64 pixels on V3D 4.2 and on V3D 7.1. V3D 4.2
 * derives the size from the configuration, V3D 7.1 is told it in the common
 * configuration. The 64 by 64 target is therefore one tile.
 */

#include <ddk/utils.h>
#include <string.h>

#include "render_list.h"

// Opcodes, from v3d_packet.xml.
#define V3D_OPCODE_END_OF_RENDERING              13U
#define V3D_OPCODE_RETURN_FROM_SUB_LIST          18U
#define V3D_OPCODE_FLUSH_VCD_CACHE               19U
#define V3D_OPCODE_START_OF_GENERIC_TILE_LIST    20U
#define V3D_OPCODE_SUPERTILE_COORDINATES         23U
#define V3D_OPCODE_CLEAR_TILE_BUFFERS            25U
#define V3D_OPCODE_END_OF_LOADS                  26U
#define V3D_OPCODE_END_OF_TILE_MARKER            27U
#define V3D_OPCODE_STORE_TILE_BUFFER_GENERAL     29U
#define V3D_OPCODE_TILE_RENDERING_MODE_CFG       121U
#define V3D_OPCODE_SUPERTILE_CFG                 122U
#define V3D_OPCODE_TILE_LIST_SET_BASE            123U
#define V3D_OPCODE_TILE_COORDINATES              124U
#define V3D_OPCODE_TILE_COORDINATES_IMPLICIT     125U
#define V3D_OPCODE_TILE_LIST_INITIAL_BLOCK_SIZE  126U

// The sub-ids of packet 121. "Common" is the same on both versions. The
// render target and the depth and stencil values have other sub-ids on 7.1.
#define V3D_CFG_COMMON                 0U
#define V3D42_CFG_COLOR                1U
#define V3D42_CFG_ZS_CLEAR_VALUES      2U
#define V3D42_CFG_CLEAR_COLORS_PART1   3U
#define V3D71_CFG_ZS_CLEAR_VALUES      1U
#define V3D71_CFG_RENDER_TARGET_PART1  2U

// "Buffer to Store" of a store: render target 0, or no buffer.
#define V3D_STORE_RENDER_TARGET_0 0U
#define V3D_STORE_NONE            8U

// "Memory Format" of a store: Raster, rows one after the other.
#define V3D_MEMORY_FORMAT_RASTER 0U

// "Output Image Format" of a store: rgba8, one byte for each channel.
#define V3D_OUTPUT_IMAGE_FORMAT_RGBA8 27U

// "Internal Type" of a render target on V3D 4.2: 8, an 8 bit unsigned
// normalized channel. "Internal BPP": 0, 32 bits for each pixel.
#define V3D42_INTERNAL_TYPE_8 2U
#define V3D_INTERNAL_BPP_32   0U

// "Render Target Type Clamp" on V3D 7.1, which joins the internal type and
// the clamp: 8, the type of 4.2 without clamping. This is what Mesa picks
// for an 8 bit RGBA format (v3dX(clamp_for_format_and_type) in v3dx_rcl.c).
#define V3D71_TYPE_CLAMP_8 8U

// "Size of first block in chained tile lists": 1, blocks of 128 bytes, the
// size Mesa uses (V3D_TILE_ALLOC_INITIAL_BLOCK_SIZE in v3d_limits.h).
#define V3D_TILE_BLOCK_128_BYTES 1U

// "Log2 Tile Width" and "Log2 Tile Height" on V3D 7.1: 3, 64 pixels.
#define V3D71_LOG2_TILE_64 3U

// The tile list base must be a multiple of 64, because the packet keeps only
// address bits 6 to 31.
#define V3D_TILE_LIST_BASE_ALIGNMENT 64U

// The depth clear value, 1.0 as an IEEE single precision float. The target
// has no depth buffer, so the value is never used. It is given so the
// configuration matches a normal clear.
#define V3D_DEPTH_CLEAR_ONE 0x3F800000U

// The frame in tiles. The target is one tile, see the top of the file, and
// one supertile of one tile covers it.
#define V3D_FRAME_TILES 1U

// Bytes of the packets that end the render list: a Supertile Coordinates
// packet (the opcode and 2 bytes of fields) for each pass, then the End of
// Rendering packet (the opcode alone).
#define V3D_SUPERTILE_PACKET_BYTES     3U
#define V3D_END_OF_RENDERING_BYTES     1U

/**
 * A list being written into the list buffer image.
 * Bytes: The list buffer image.
 * Offset: Where the next packet goes.
 * Limit: First byte after the part of the buffer this list may use.
 */
struct __ListWriter {
    uint8_t* Bytes;
    uint32_t Offset;
    uint32_t Limit;
};

/**
 * @brief Starts a packet: writes the opcode and returns the bytes of its
 * fields. The image is larger than every part, so a packet past the limit
 * still lands inside it. The limit is checked once the list is complete
 * (__Finish).
 */
static uint8_t*
__Packet(
    _In_ struct __ListWriter* writer,
    _In_ uint8_t              opcode,
    _In_ uint32_t             fieldBytes)
{
    uint8_t* packet = &writer->Bytes[writer->Offset];

    packet[0] = opcode;
    writer->Offset += 1U + fieldBytes;
    return &packet[1];
}

/**
 * @brief Writes one field. start and size are the field's first bit and size
 * from v3d_packet.xml. The value must fit in size bits. The bytes are zero
 * when the packet starts, so the field bits are only set, never cleared.
 */
static void
__PutBits(
    _In_ uint8_t* fields,
    _In_ uint32_t start,
    _In_ uint32_t size,
    _In_ uint64_t value)
{
    uint32_t bit;

    for (bit = 0; bit < size; bit++) {
        if (value & (UINT64_C(1) << bit)) {
            fields[(start + bit) / 8U] |= (uint8_t)(1U << ((start + bit) % 8U));
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// Packets without fields. Each is its opcode alone.

static void
__EndOfRendering(
    _In_ struct __ListWriter* writer)
{
    (void)__Packet(writer, V3D_OPCODE_END_OF_RENDERING, 0);
}

static void
__ReturnFromSubList(
    _In_ struct __ListWriter* writer)
{
    (void)__Packet(writer, V3D_OPCODE_RETURN_FROM_SUB_LIST, 0);
}

static void
__FlushVcdCache(
    _In_ struct __ListWriter* writer)
{
    (void)__Packet(writer, V3D_OPCODE_FLUSH_VCD_CACHE, 0);
}

static void
__EndOfLoads(
    _In_ struct __ListWriter* writer)
{
    (void)__Packet(writer, V3D_OPCODE_END_OF_LOADS, 0);
}

static void
__EndOfTileMarker(
    _In_ struct __ListWriter* writer)
{
    (void)__Packet(writer, V3D_OPCODE_END_OF_TILE_MARKER, 0);
}

// Tile Coordinates Implicit: the generic tile list works on the tile the
// supertile walk is at.
static void
__TileCoordinatesImplicit(
    _In_ struct __ListWriter* writer)
{
    (void)__Packet(writer, V3D_OPCODE_TILE_COORDINATES_IMPLICIT, 0);
}

/////////////////////////////////////////////////////////////////////////////
// Packets with fields.

// Clear the tile buffer to the clear values of the configuration.
// V3D 4.2, "Clear Tile Buffers" (25), 1 byte of fields:
//   0, 1 bit  Clear all Render Targets
//   1, 1 bit  Clear Z/Stencil Buffer
// V3D 7.1, "Clear Render Targets" (25), no fields.
static void
__ClearTileBuffers(
    _In_ struct __ListWriter* writer,
    _In_ enum V3dClearVersion version)
{
    uint8_t* fields;

    if (version == V3dClearVersion71) {
        (void)__Packet(writer, V3D_OPCODE_CLEAR_TILE_BUFFERS, 0);
        return;
    }
    fields = __Packet(writer, V3D_OPCODE_CLEAR_TILE_BUFFERS, 1);
    __PutBits(fields, 0, 1, 1);
    __PutBits(fields, 1, 1, 1);
}

// "Tile Coordinates" (124), 3 bytes of fields:
//   0, 12 bits   tile column number
//   12, 12 bits  tile row number
static void
__TileCoordinates(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             column,
    _In_ uint32_t             row)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_COORDINATES, 3);

    __PutBits(fields, 0, 12, column);
    __PutBits(fields, 12, 12, row);
}

// "Supertile Coordinates" (23), 2 bytes of fields. Runs the generic tile
// list for every tile of the supertile.
//   0, 8 bits  column number in supertiles
//   8, 8 bits  row number in supertiles
static void
__SupertileCoordinates(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             column,
    _In_ uint32_t             row)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_SUPERTILE_COORDINATES, 2);

    __PutBits(fields, 0, 8, column);
    __PutBits(fields, 8, 8, row);
}

// "Store Tile Buffer General" (29), 12 bytes of fields:
//   0, 4 bits    Buffer to Store
//   4, 3 bits    Memory Format
//   7, 1 bit     Flip Y (0)
//   8, 2 bits    Dither Mode (0, none)
//   10, 2 bits   Decimate mode (0, sample 0)
//   12, 6 bits   Output Image Format
//   18, 1 bit    Clear buffer being stored (0)
//   19, 1 bit    Channel Reverse (0)
//   20, 1 bit    R/B swap (0)
//   28, 20 bits  Height in UB or Stride: the row length in bytes for Raster.
//                The clear target has rows of V3D_CLEAR_ROW_BYTES. A tile
//                stored into a larger image gets the image's rows.
//   48, 16 bits  Height (0, only used to flip the image)
//   64, 32 bits  Address
// A store of no buffer writes nothing and leaves every other field zero, as
// Mesa does.
static void
__StoreNothing(
    _In_ struct __ListWriter* writer)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_STORE_TILE_BUFFER_GENERAL, 12);

    __PutBits(fields, 0, 4, V3D_STORE_NONE);
}

static void
__StoreRenderTarget(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             targetAddress,
    _In_ uint32_t             rowBytes)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_STORE_TILE_BUFFER_GENERAL, 12);

    __PutBits(fields, 0, 4, V3D_STORE_RENDER_TARGET_0);
    __PutBits(fields, 4, 3, V3D_MEMORY_FORMAT_RASTER);
    __PutBits(fields, 12, 6, V3D_OUTPUT_IMAGE_FORMAT_RGBA8);
    __PutBits(fields, 28, 20, rowBytes);
    __PutBits(fields, 64, 32, targetAddress);
}

// "Start Address of Generic Tile List" (20), 8 bytes of fields:
//   0, 32 bits   start
//   32, 32 bits  end, the first address after the list
static void
__StartOfGenericTileList(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             start,
    _In_ uint32_t             end)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_START_OF_GENERIC_TILE_LIST, 8);

    __PutBits(fields, 0, 32, start);
    __PutBits(fields, 32, 32, end);
}

// "Tile List Initial Block Size" (126), 1 byte of fields:
//   0, 2 bits  Size of first block in chained tile lists
//   2, 1 bit   Use auto-chained tile lists
static void
__TileListInitialBlockSize(
    _In_ struct __ListWriter* writer)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_LIST_INITIAL_BLOCK_SIZE, 1);

    __PutBits(fields, 0, 2, V3D_TILE_BLOCK_128_BYTES);
    __PutBits(fields, 2, 1, 1);
}

// "Multicore Rendering Tile List Set Base" (123), 4 bytes of fields:
//   0, 4 bits   Tile List Set Number (0)
//   6, 26 bits  address, bits 6 to 31 of it
static void
__TileListSetBase(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             address)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_LIST_SET_BASE, 4);

    __PutBits(fields, 6, 26, address >> 6);
}

// "Multicore Rendering Supertile Cfg" (122), 8 bytes of fields:
//   0, 8 bits    Supertile Width in Tiles, minus one
//   8, 8 bits    Supertile Height in Tiles, minus one
//   16, 8 bits   Total Frame Width in Supertiles
//   24, 8 bits   Total Frame Height in Supertiles
//   32, 12 bits  Total Frame Width in Tiles
//   44, 12 bits  Total Frame Height in Tiles
//   56, 1 bit    Multicore Enable (0)
//   60, 1 bit    Supertile Raster Order (0)
//   61, 3 bits   Number of Bin Tile Lists, minus one
// One tile, in one supertile of one tile, with one tile list set.
static void
__SupertileConfiguration(
    _In_ struct __ListWriter* writer)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_SUPERTILE_CFG, 8);

    __PutBits(fields, 0, 8, 1U - 1U);
    __PutBits(fields, 8, 8, 1U - 1U);
    __PutBits(fields, 16, 8, V3D_FRAME_TILES);
    __PutBits(fields, 24, 8, V3D_FRAME_TILES);
    __PutBits(fields, 32, 12, V3D_FRAME_TILES);
    __PutBits(fields, 44, 12, V3D_FRAME_TILES);
    __PutBits(fields, 61, 3, 1U - 1U);
}

// "Tile Rendering Mode Cfg (Common)" (121, sub-id 0), 8 bytes of fields.
// Both versions:
//   0, 4 bits    sub-id (3 bits on 7.1, the 4th bit is zero there)
//   4, 4 bits    Number of Render Targets, minus one
//   8, 16 bits   Image Width (pixels)
//   24, 16 bits  Image Height (pixels)
//   42, 1 bit    Multisample Mode (4x) (0)
//   43, 1 bit    Double-buffer in non-ms mode (0)
//   45, 1 bit    Early-Z Test and Update Direction (0)
//   46, 1 bit    Early-Z disable: 1, there is no depth buffer
//   47, 4 bits   Internal Depth Type (0)
//   51, 1 bit    Early Depth/Stencil Clear (0)
// V3D 4.2 only:
//   40, 2 bits   Maximum BPP of all render targets
// V3D 7.1 only:
//   44, 1 bit    Depth-buffer disable (0, Mesa's GL driver leaves it clear)
//   52, 3 bits   Log2 Tile Width
//   55, 3 bits   Log2 Tile Height
static void
__ConfigurationCommon(
    _In_ struct __ListWriter* writer,
    _In_ enum V3dClearVersion version)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_RENDERING_MODE_CFG, 8);

    __PutBits(fields, 0, 4, V3D_CFG_COMMON);
    __PutBits(fields, 4, 4, 1U - 1U);
    __PutBits(fields, 8, 16, V3D_CLEAR_WIDTH);
    __PutBits(fields, 24, 16, V3D_CLEAR_HEIGHT);
    __PutBits(fields, 46, 1, 1);
    if (version == V3dClearVersion42) {
        __PutBits(fields, 40, 2, V3D_INTERNAL_BPP_32);
    } else {
        __PutBits(fields, 52, 3, V3D71_LOG2_TILE_64);
        __PutBits(fields, 55, 3, V3D71_LOG2_TILE_64);
    }
}

// V3D 4.2, "Tile Rendering Mode Cfg (Clear Colors Part1)" (121, sub-id 3),
// 8 bytes of fields:
//   0, 4 bits    sub-id
//   4, 4 bits    Render Target number (0)
//   8, 32 bits   Clear Color low 32 bits
//   40, 24 bits  Clear Color next 24 bits (0, a 32 bit target has no more)
static void
__ClearColorPart1(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             color)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_RENDERING_MODE_CFG, 8);

    __PutBits(fields, 0, 4, V3D42_CFG_CLEAR_COLORS_PART1);
    __PutBits(fields, 8, 32, color);
}

// V3D 4.2, "Tile Rendering Mode Cfg (Color)" (121, sub-id 1), 8 bytes of
// fields. Render target 0 is 32 bits of type 8 without clamping. Render
// targets 1 to 3 are not used and stay zero, as in Mesa.
//   0, 4 bits    sub-id
//   4, 2 bits    Render Target 0 Internal BPP
//   6, 4 bits    Render Target 0 Internal Type
//   10, 2 bits   Render Target 0 Clamp (0, none)
static void
__ConfigurationColor(
    _In_ struct __ListWriter* writer)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_RENDERING_MODE_CFG, 8);

    __PutBits(fields, 0, 4, V3D42_CFG_COLOR);
    __PutBits(fields, 4, 2, V3D_INTERNAL_BPP_32);
    __PutBits(fields, 6, 4, V3D42_INTERNAL_TYPE_8);
}

// V3D 7.1, "Tile Rendering Mode Cfg (Render Target Part1)" (121, sub-id 2),
// 8 bytes of fields:
//   0, 3 bits    sub-id
//   3, 3 bits    Render Target number (0)
//   7, 11 bits   Base Address in the tile buffer, in units of 512 bits (0)
//   18, 7 bits   Stride, minus one
//   25, 2 bits   Internal BPP
//   27, 5 bits   Internal Type and Clamping
//   32, 32 bits  Clear Color low bits
// The stride is how far apart two rows of the tile lie in the tile buffer,
// in units of 128 bits, counted over two rows: the tile width times the
// 32 bit words of a pixel, divided by two. Mesa computes it the same way
// (v3d_compute_rt_row_row_stride_128_bits in v3d_util.c): 64 * 1 / 2 = 32.
static void
__RenderTargetPart1(
    _In_ struct __ListWriter* writer,
    _In_ uint32_t             color)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_RENDERING_MODE_CFG, 8);
    uint32_t stride = (V3D_CLEAR_WIDTH * 1U) / 2U;

    __PutBits(fields, 0, 3, V3D71_CFG_RENDER_TARGET_PART1);
    __PutBits(fields, 18, 7, stride - 1U);
    __PutBits(fields, 25, 2, V3D_INTERNAL_BPP_32);
    __PutBits(fields, 27, 5, V3D71_TYPE_CLAMP_8);
    __PutBits(fields, 32, 32, color);
}

// "Tile Rendering Mode Cfg (ZS Clear Values)" (121), sub-id 2 on V3D 4.2
// and 1 on V3D 7.1, 8 bytes of fields. It ends the configuration.
//   0, 4 bits    sub-id
//   8, 8 bits    Stencil Clear Value (0)
//   16, 32 bits  Z Clear Value, a float
static void
__ConfigurationDepthStencil(
    _In_ struct __ListWriter* writer,
    _In_ enum V3dClearVersion version)
{
    uint8_t* fields = __Packet(writer, V3D_OPCODE_TILE_RENDERING_MODE_CFG, 8);
    uint32_t subId = version == V3dClearVersion42 ? V3D42_CFG_ZS_CLEAR_VALUES : V3D71_CFG_ZS_CLEAR_VALUES;

    __PutBits(fields, 0, 4, subId);
    __PutBits(fields, 16, 32, V3D_DEPTH_CLEAR_ONE);
}

/////////////////////////////////////////////////////////////////////////////
// The lists.

/**
 * @brief Writes the generic tile list. The GPU runs it once for each tile of
 * the supertile: it has nothing to load, stores the tile buffer into the
 * target, clears the tile buffer for the next tile and returns.
 */
static void
__WriteTileList(
    _In_ struct __ListWriter* writer,
    _In_ enum V3dClearVersion version,
    _In_ uint32_t             targetAddress,
    _In_ uint32_t             rowBytes)
{
    __TileCoordinatesImplicit(writer);
    __EndOfLoads(writer);
    __StoreRenderTarget(writer, targetAddress, rowBytes);
    __ClearTileBuffers(writer, version);
    __EndOfTileMarker(writer);
    __ReturnFromSubList(writer);
}

/**
 * @brief Writes the render list. The order matters to the GPU:
 * - The common configuration comes first and the depth and stencil values
 *   last. The packets between them change the state the first one set.
 * - The tile list setup comes before the first tile.
 * - The tile buffer must hold the clear colour before the first store, so
 *   the two passes that clear it come before the supertile walk.
 * @param supertileRuns How often the supertile runs the generic tile list.
 *                      At least 1.
 * @return OS_EOK, or OS_EBUFFER when the Supertile Coordinates packets of
 *         every run would not fit before the limit. Nothing is written past
 *         the limit then.
 */
static oserr_t
__WriteRenderList(
    _In_ struct __ListWriter* writer,
    _In_ enum V3dClearVersion version,
    _In_ uint32_t             listAddress,
    _In_ uint32_t             color,
    _In_ uint32_t             supertileRuns,
    _In_ uint32_t             tileListLength)
{
    uint32_t tileListStart = listAddress + V3D_CLEAR_TILE_LIST_OFFSET;
    uint64_t lastBytes;
    uint32_t pass;
    uint32_t run;

    __ConfigurationCommon(writer, version);
    if (version == V3dClearVersion42) {
        __ClearColorPart1(writer, color);
        __ConfigurationColor(writer);
    } else {
        __RenderTargetPart1(writer, color);
    }
    __ConfigurationDepthStencil(writer, version);

    __TileListInitialBlockSize(writer);
    __TileListSetBase(writer, listAddress + V3D_CLEAR_TILE_LIST_BASE_OFFSET);
    __SupertileConfiguration(writer);

    // Mesa names the tile with its coordinates before the first pass, and
    // again before each later pass.
    __TileCoordinates(writer, 0, 0);
    for (pass = 0; pass < 2; pass++) {
        if (pass > 0) {
            __TileCoordinates(writer, 0, 0);
        }
        __EndOfLoads(writer);
        __StoreNothing(writer);
        if (pass == 0) {
            __ClearTileBuffers(writer, version);
        }
        __EndOfTileMarker(writer);
    }
    __FlushVcdCache(writer);

    __StartOfGenericTileList(writer, tileListStart, tileListStart + tileListLength);

    // The image is only as large as the buffer, so the count is checked
    // before the packets are written, not after.
    lastBytes = (uint64_t)supertileRuns * V3D_SUPERTILE_PACKET_BYTES + V3D_END_OF_RENDERING_BYTES;
    if (writer->Offset > writer->Limit || lastBytes > writer->Limit - writer->Offset) {
        ERROR("v3d-clear: %u runs of the supertile need %llu bytes from byte %u, the render list ends at %u",
              supertileRuns, (unsigned long long)lastBytes, writer->Offset, writer->Limit);
        return OS_EBUFFER;
    }
    for (run = 0; run < supertileRuns; run++) {
        __SupertileCoordinates(writer, 0, 0);
    }
    __EndOfRendering(writer);
    return OS_EOK;
}

/**
 * @brief Checks that a list stayed inside its part of the buffer.
 * @return OS_EOK, or OS_EBUFFER when it did not.
 */
static oserr_t
__Finish(
    _In_ const struct __ListWriter* writer,
    _In_ const char*                name)
{
    if (writer->Offset > writer->Limit) {
        ERROR("v3d-clear: the %s ends at byte %u, after its limit %u", name, writer->Offset, writer->Limit);
        return OS_EBUFFER;
    }
    return OS_EOK;
}

oserr_t
V3dClearBuildLists(
    _In_  enum V3dClearVersion  version,
    _In_  uint32_t              listAddress,
    _In_  uint32_t              targetAddress,
    _In_  uint32_t              color,
    _In_  uint32_t              supertileRuns,
    _Out_ struct V3dClearLists* listsOut)
{
    return V3dClearBuildListsWithStride(version, listAddress, targetAddress, V3D_CLEAR_ROW_BYTES, color,
                                        supertileRuns, listsOut);
}

oserr_t
V3dClearBuildListsWithStride(
    _In_  enum V3dClearVersion  version,
    _In_  uint32_t              listAddress,
    _In_  uint32_t              targetAddress,
    _In_  uint32_t              rowBytes,
    _In_  uint32_t              color,
    _In_  uint32_t              supertileRuns,
    _Out_ struct V3dClearLists* listsOut)
{
    struct __ListWriter tileList = {
        .Bytes = listsOut->Bytes,
        .Offset = V3D_CLEAR_TILE_LIST_OFFSET,
        .Limit = V3D_CLEAR_TILE_LIST_BASE_OFFSET
    };
    struct __ListWriter renderList = {
        .Bytes = listsOut->Bytes,
        .Offset = V3D_CLEAR_RENDER_LIST_OFFSET,
        .Limit = V3D_CLEAR_TILE_LIST_OFFSET
    };
    oserr_t status;

    if (version != V3dClearVersion42 && version != V3dClearVersion71) {
        ERROR("v3d-clear: no render list is known for version %u", (uint32_t)version);
        return OS_EINVALPARAMS;
    }
    if (((listAddress + V3D_CLEAR_TILE_LIST_BASE_OFFSET) % V3D_TILE_LIST_BASE_ALIGNMENT) != 0) {
        ERROR("v3d-clear: the list buffer address 0x%x is not a multiple of %u", listAddress,
              V3D_TILE_LIST_BASE_ALIGNMENT);
        return OS_EINVALPARAMS;
    }
    if (supertileRuns == 0) {
        ERROR("v3d-clear: a render list must run the supertile at least once");
        return OS_EINVALPARAMS;
    }
    if (rowBytes < V3D_CLEAR_ROW_BYTES || rowBytes > V3D_CLEAR_MAX_ROW_BYTES ||
        (rowBytes % V3D_CLEAR_BYTES_PER_PIXEL) != 0) {
        ERROR("v3d-clear: a row of %u bytes does not hold the tile or does not fit the store packet", rowBytes);
        return OS_EINVALPARAMS;
    }

    // The tile list is written first, because the render list needs its end.
    memset(listsOut, 0, sizeof(*listsOut));
    __WriteTileList(&tileList, version, targetAddress, rowBytes);
    status = __Finish(&tileList, "generic tile list");
    if (status != OS_EOK) {
        return status;
    }
    listsOut->TileListLength = tileList.Offset - V3D_CLEAR_TILE_LIST_OFFSET;

    status = __WriteRenderList(&renderList, version, listAddress, color, supertileRuns, listsOut->TileListLength);
    if (status != OS_EOK) {
        return status;
    }
    status = __Finish(&renderList, "render list");
    if (status != OS_EOK) {
        return status;
    }
    listsOut->RenderLength = renderList.Offset - V3D_CLEAR_RENDER_LIST_OFFSET;
    return OS_EOK;
}
