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
 * Input board test: the state of shift, control and alt.
 *
 * The modifiers of an input event only tell about the key of the event itself. A key that is
 * pressed while shift is held does not carry the shift bit. So a program that needs to know
 * what is held keeps the state itself, from the press and the release of these keys.
 *
 * The state is a set of the VK_MODIFIER_* bits of os/keycodes.h, with one bit for the left
 * and one for the right key.
 */

#ifndef __INPUTTEST_MODIFIERS_H__
#define __INPUTTEST_MODIFIERS_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Room for the longest text of InputModifiersText.
#define INPUT_MODIFIERS_TEXT_BYTES 32U

/**
 * @brief The state after a key event. Another key than shift, control and alt changes
 * nothing.
 * @param held The state before the event.
 */
__EXTERN uint16_t
InputModifiersAfter(
    _In_ uint16_t held,
    _In_ uint8_t  keyCode,
    _In_ bool     pressed);

/**
 * @brief Writes a state as text, for example "shift+alt", or "none". The left and the right
 * key have the same name.
 * @param text Receives the text, terminated.
 * @param textBytes The size of text. INPUT_MODIFIERS_TEXT_BYTES is always enough.
 */
__EXTERN void
InputModifiersText(
    _In_  uint16_t held,
    _Out_ char*    text,
    _In_  size_t   textBytes);

#endif //!__INPUTTEST_MODIFIERS_H__
