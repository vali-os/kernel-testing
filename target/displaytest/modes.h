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
 * Display board test, the modes mode (S12 of docs/display-mode-setting-design.md).
 *
 * The program goes through the list of modes of output 0. For each mode it makes one
 * image of the mode's size, applies it, waits until it is shown and holds it for a
 * few seconds. At the end it goes back to mode 0. A mode whose image cannot be made
 * is skipped. After a mode that fails the program applies mode 0 again and goes on
 * with the next one.
 *
 * The picture tells which mode it is and whether its size is right: a white border
 * at the outermost pixels of all four edges, and as many yellow blocks as the
 * number of the mode, ten in a row. Mode 0 has no block.
 *
 * This file holds the steps. displaytest.c gives them their calls on Vali, and the
 * host test testing/graphics/displaytest_modes_test.c gives them stand-ins.
 */

#ifndef __DISPLAYTEST_MODES_H__
#define __DISPLAYTEST_MODES_H__

#include <os/osdefs.h>
#include <stdbool.h>

// How long each mode stays on the screen.
#define DISPLAY_MODES_HOLD_NS (UINT64_C(4) * 1000000000U)

// The colours of the picture as XRGB8888 words.
#define DISPLAY_MODES_BACKGROUND 0x00102040U
#define DISPLAY_MODES_BORDER     0x00FFFFFFU
#define DISPLAY_MODES_BLOCK      0x00FFFF00U

// The blocks in one row, so a row stands for ten.
#define DISPLAY_MODES_ROW_BLOCKS 10U

// The images the program has at once: the one on the screen, and the one of the
// next mode. Each has a slot.
#define DISPLAY_MODES_SLOTS 2U

/** One mode, as get_mode describes it. */
struct DisplayModesMode {
    uint32_t Width;
    uint32_t Height;
    uint32_t RefreshMillihertz;
    bool     Preferred;
};

/**
 * The pixels of one image, mapped for the CPU.
 * Stride: Bytes from the start of one row to the start of the next.
 */
struct DisplayModesImage {
    uint32_t* Pixels;
    uint32_t  Width;
    uint32_t  Height;
    uint32_t  Stride;
};

/**
 * The calls of the steps. displaytest.c gives the Vali ones, which log the failures
 * of their own steps without the word FAIL.
 * ReadMode: Reads one mode of output 0 (get_mode).
 * MakeImage: Creates an image of a size in a free slot and maps it. A failure leaves
 *            the slot free.
 * Apply: Shows the image of a slot in a mode (apply_state), which has the refresh rate
 *        given. Tries again while an earlier list is not taken yet (apply.h). The answer
 *        is the status of the display module, or OS_ETIMEOUT.
 * WaitShown: Waits for the presented event of the last image that was applied.
 *            OS_ETIMEOUT when it did not come.
 * DropImage: Releases the image of a slot and its mapping, and frees the slot. The
 *            display module keeps the storage while the image is on the screen.
 * Now: The monotonic time in nanoseconds.
 * Sleep: Waits for a number of nanoseconds.
 */
struct DisplayModesCalls {
    void* Context;
    oserr_t (*ReadMode)(
        _In_  void*                    context,
        _In_  uint32_t                 index,
        _Out_ struct DisplayModesMode* modeOut);
    oserr_t (*MakeImage)(
        _In_  void*                     context,
        _In_  uint32_t                  slot,
        _In_  uint32_t                  width,
        _In_  uint32_t                  height,
        _Out_ struct DisplayModesImage* imageOut);
    oserr_t (*Apply)(
        _In_ void*    context,
        _In_ uint32_t slot,
        _In_ uint32_t mode,
        _In_ uint32_t refreshMillihertz);
    oserr_t (*WaitShown)(
        _In_ void*    context,
        _In_ uint32_t slot);
    void (*DropImage)(
        _In_ void*    context,
        _In_ uint32_t slot);
    uint64_t (*Now)(
        _In_ void* context);
    void (*Sleep)(
        _In_ void*    context,
        _In_ uint64_t nanoseconds);
};

/**
 * @brief Paints the picture of a mode into an image.
 * @param number The number of the mode, which is the count of blocks.
 */
void
DisplayModesPaint(
    _In_ const struct DisplayModesImage* image,
    _In_ uint32_t                        number);

/**
 * @brief Goes through every mode and back to mode 0. Logs one line for each mode, and
 * a PASS line or a FAIL line at the end that counts the modes shown, skipped and
 * failed. The test fails when a mode failed, and when mode 0 cannot be shown again. It
 * goes on with the next mode after a failure, as long as mode 0 comes back. A skipped
 * mode does not fail the test.
 * @param modeCount The number of modes of the output.
 * @return OS_EOK for a PASS line, the status that kept mode 0 from coming back, or the
 *         status of the first mode that failed.
 */
oserr_t
DisplayModesRun(
    _In_ const struct DisplayModesCalls* calls,
    _In_ uint32_t                        modeCount);

#endif //!__DISPLAYTEST_MODES_H__
