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
 * Input board test: the state of shift, control and alt. See modifiers.h.
 */

#include <os/keycodes.h>
#include <stdio.h>

#include "modifiers.h"

#define __SHIFT   (VK_MODIFIER_LSHIFT | VK_MODIFIER_RSHIFT)
#define __CONTROL (VK_MODIFIER_LCTRL | VK_MODIFIER_RCTRL)
#define __ALT     (VK_MODIFIER_LALT | VK_MODIFIER_RALT)

/** The bit of a key, or 0 for a key that is no modifier. */
static uint16_t
__BitOf(
    _In_ uint8_t keyCode)
{
    switch (keyCode) {
        case VK_LSHIFT:   return VK_MODIFIER_LSHIFT;
        case VK_RSHIFT:   return VK_MODIFIER_RSHIFT;
        case VK_LCONTROL: return VK_MODIFIER_LCTRL;
        case VK_RCONTROL: return VK_MODIFIER_RCTRL;
        case VK_LALT:     return VK_MODIFIER_LALT;
        case VK_RALT:     return VK_MODIFIER_RALT;
        default:          return 0;
    }
}

uint16_t
InputModifiersAfter(
    _In_ uint16_t held,
    _In_ uint8_t  keyCode,
    _In_ bool     pressed)
{
    uint16_t bit = __BitOf(keyCode);

    return (uint16_t)(pressed ? held | bit : held & ~bit);
}

void
InputModifiersText(
    _In_  uint16_t held,
    _Out_ char*    text,
    _In_  size_t   textBytes)
{
    bool shift = (held & __SHIFT) != 0;
    bool control = (held & __CONTROL) != 0;
    bool alt = (held & __ALT) != 0;

    if (!shift && !control && !alt) {
        snprintf(text, textBytes, "none");
        return;
    }
    snprintf(text, textBytes, "%s%s%s%s%s", shift ? "shift" : "", shift && (control || alt) ? "+" : "",
             control ? "control" : "", control && alt ? "+" : "", alt ? "alt" : "");
}
