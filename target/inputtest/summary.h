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
 * Input board test: what the test saw, and whether it passed.
 */

#ifndef __INPUTTEST_SUMMARY_H__
#define __INPUTTEST_SUMMARY_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Room for the longest text of InputSummaryButtons.
#define INPUT_SUMMARY_BUTTONS_BYTES 128U

/**
 * @brief What the test saw. Set it to zero before the first use.
 * Keys: The key events, a press and a release each count as one. A mouse button is no key.
 * Pointers: The pointer events.
 * Buttons: A bit for each mouse button that was pressed, from VK_LBUTTON up.
 * WheelMoved: A pointer event had a value for the wheel (relZ).
 * FirstVertical: The first vertical move that was not 0. Its sign tells which way the mouse
 *                counts, when the person moved the mouse up first.
 */
struct InputSummary {
    uint32_t Keys;
    uint32_t Pointers;
    uint32_t Buttons;
    bool     WheelMoved;
    int16_t  FirstVertical;
};

// The kinds of device that the test checks, as bits of a set. A person can have only one of
// them at hand, so the test asks only for the events of a kind that was found.
#define INPUT_KIND_KEYBOARD 0x1U
#define INPUT_KIND_MOUSE    0x2U

/** The end of the test. The first of the failures that applies is the one that counts. */
enum InputVerdict {
    InputVerdictPass,
    InputVerdictNoDevice,
    // There were input devices, and none of them is a keyboard or a mouse.
    InputVerdictNoKind,
    InputVerdictNoKey,
    InputVerdictNoPointer
};

/** @brief Tells a mouse button from a key. Both come as button_event. */
__EXTERN bool
InputIsMouseButton(
    _In_ uint8_t keyCode);

/** @brief The name of a mouse button, for example "left". */
__EXTERN const char*
InputButtonName(
    _In_ uint8_t keyCode);

/** @brief Counts a button_event, which is a key or a mouse button. */
__EXTERN void
InputSummaryAddButton(
    _InOut_ struct InputSummary* summary,
    _In_    uint8_t              keyCode,
    _In_    bool                 pressed);

/** @brief Counts a cursor_event. */
__EXTERN void
InputSummaryAddPointer(
    _InOut_ struct InputSummary* summary,
    _In_    int16_t              relativeY,
    _In_    int16_t              relativeZ);

/**
 * @brief Writes the names of the mouse buttons that were pressed, for example "left, right",
 * or "none".
 * @param textBytes The size of text. INPUT_SUMMARY_BUTTONS_BYTES is always enough.
 */
__EXTERN void
InputSummaryButtons(
    _In_  const struct InputSummary* summary,
    _Out_ char*                      text,
    _In_  size_t                     textBytes);

/**
 * @brief Decides the end of the test. A keyboard needs a key event, and a mouse needs a
 * pointer event.
 * @param deviceCount The number of input devices that were found, also those that left.
 * @param kinds The INPUT_KIND_* of these devices.
 */
__EXTERN enum InputVerdict
InputSummaryVerdict(
    _In_ const struct InputSummary* summary,
    _In_ uint32_t                   deviceCount,
    _In_ uint32_t                   kinds);

/**
 * @brief The last line of the test without its prefix, for example "FAIL: no key event". A
 * pass names the kinds that were checked.
 */
__EXTERN const char*
InputVerdictText(
    _In_ enum InputVerdict verdict,
    _In_ uint32_t          kinds);

/** @brief What the person at the board has to do with the kinds that were found. */
__EXTERN const char*
InputInstruction(
    _In_ uint32_t kinds);

#endif //!__INPUTTEST_SUMMARY_H__
