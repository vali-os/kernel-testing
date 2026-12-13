/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_CLEAR_MESA_H__
#define __GRAPHICS_V3D_CLEAR_MESA_H__

/**
 * The render lists of the clear test of the V3D board test
 * (testing/target/v3dtest), packed a second time with Mesa's own packer.
 * v3d_clear_mesa.c is compiled once for V3D 4.2 and once for 7.1, with the
 * pack headers that Mesa's gen_pack_header.py makes from v3d_packet.xml.
 * Mesa's headers and the Vali headers do not mix, so this interface uses
 * plain C types only.
 *
 * The values of each packet are given here a second time, independently of
 * the program. The test graphics-v3d-clear-list then checks that both
 * encodings give the same bytes. A wrong bit position or size in the
 * program, or a field it forgot, makes them differ.
 */
#include <stddef.h>
#include <stdint.h>

/**
 * What the lists depend on.
 * ListAddress, TargetAddress: GPU addresses of the list buffer and the target.
 * Width, Height, RowBytes: The target: 8 bit RGBA, rows without padding.
 * Color: The clear colour, red in the low byte.
 * SupertileRuns: How many Supertile Coordinates packets for supertile (0, 0)
 *         the render list holds, one after the other. At least 1.
 * RenderListOffset, TileListOffset, TileListBaseOffset: Where the render
 *         list, the generic tile list and the tile list base sit in the list
 *         buffer.
 */
struct V3dClearMesaFrame {
    uint32_t ListAddress;
    uint32_t TargetAddress;
    uint32_t Width;
    uint32_t Height;
    uint32_t RowBytes;
    uint32_t Color;
    uint32_t SupertileRuns;
    uint32_t RenderListOffset;
    uint32_t TileListOffset;
    uint32_t TileListBaseOffset;
};

/**
 * @brief Pack both lists into a zeroed list buffer image with Mesa's packer.
 * @param frame The values.
 * @param bytes The image. Must be large enough for both lists at their
 *              offsets, and zero.
 * @param renderLengthOut, tileListLengthOut Receive the list lengths.
 */
void
v3d42_clear_mesa_pack(
    const struct V3dClearMesaFrame* frame,
    uint8_t*                        bytes,
    uint32_t*                       renderLengthOut,
    uint32_t*                       tileListLengthOut);

/** @brief The same for V3D 7.1. */
void
v3d71_clear_mesa_pack(
    const struct V3dClearMesaFrame* frame,
    uint8_t*                        bytes,
    uint32_t*                       renderLengthOut,
    uint32_t*                       tileListLengthOut);

/**
 * @brief Packs count NOP packets with Mesa's packer, for the hang list of
 * the reset test (testing/target/v3dtest/reset.h).
 * @param bytes Receives the packets. Must hold count bytes, one a packet.
 * @param count Number of packets.
 */
void
v3d42_clear_mesa_pack_nops(
    uint8_t* bytes,
    uint32_t count);

/** @brief The same for V3D 7.1. */
void
v3d71_clear_mesa_pack_nops(
    uint8_t* bytes,
    uint32_t count);

#endif
