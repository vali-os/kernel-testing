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
 * Input board test: what the test saw, and whether it passed. See summary.h.
 */

#include <os/keycodes.h>
#include <stdio.h>

#include "summary.h"

static const char* g_buttonNames[] = {
    [VK_LBUTTON - VK_LBUTTON]  = "left",
    [VK_MBUTTON - VK_LBUTTON]  = "middle",
    [VK_RBUTTON - VK_LBUTTON]  = "right",
    [VK_XBUTTON0 - VK_LBUTTON] = "extra 0",
    [VK_XBUTTON1 - VK_LBUTTON] = "extra 1",
    [VK_XBUTTON2 - VK_LBUTTON] = "extra 2",
    [VK_XBUTTON3 - VK_LBUTTON] = "extra 3",
    [VK_XBUTTON4 - VK_LBUTTON] = "extra 4",
    [VK_XBUTTON5 - VK_LBUTTON] = "extra 5",
    [VK_XBUTTON6 - VK_LBUTTON] = "extra 6",
    [VK_XBUTTON7 - VK_LBUTTON] = "extra 7"
};

#define __BUTTON_COUNT (sizeof(g_buttonNames) / sizeof(g_buttonNames[0]))

bool
InputIsMouseButton(
    _In_ uint8_t keyCode)
{
    return keyCode >= VK_LBUTTON && keyCode < VK_LBUTTON + __BUTTON_COUNT;
}

const char*
InputButtonName(
    _In_ uint8_t keyCode)
{
    return InputIsMouseButton(keyCode) ? g_buttonNames[keyCode - VK_LBUTTON] : "unknown";
}

void
InputSummaryAddButton(
    _InOut_ struct InputSummary* summary,
    _In_    uint8_t              keyCode,
    _In_    bool                 pressed)
{
    if (!InputIsMouseButton(keyCode)) {
        summary->Keys++;
    } else if (pressed) {
        summary->Buttons |= 1U << (keyCode - VK_LBUTTON);
    }
}

void
InputSummaryAddPointer(
    _InOut_ struct InputSummary* summary,
    _In_    int16_t              relativeY,
    _In_    int16_t              relativeZ)
{
    summary->Pointers++;
    if (relativeZ != 0) {
        summary->WheelMoved = true;
    }
    if (summary->FirstVertical == 0) {
        summary->FirstVertical = relativeY;
    }
}

void
InputSummaryButtons(
    _In_  const struct InputSummary* summary,
    _Out_ char*                      text,
    _In_  size_t                     textBytes)
{
    size_t   length = 0;
    uint32_t i;

    snprintf(text, textBytes, "none");
    for (i = 0; i < __BUTTON_COUNT && length < textBytes; i++) {
        if ((summary->Buttons & (1U << i)) != 0) {
            length += (size_t)snprintf(&text[length], textBytes - length, "%s%s", length != 0 ? ", " : "",
                                       g_buttonNames[i]);
        }
    }
}

enum InputVerdict
InputSummaryVerdict(
    _In_ const struct InputSummary* summary,
    _In_ uint32_t                   deviceCount,
    _In_ uint32_t                   kinds)
{
    if (deviceCount == 0) {
        return InputVerdictNoDevice;
    }
    if (kinds == 0) {
        return InputVerdictNoKind;
    }
    if ((kinds & INPUT_KIND_KEYBOARD) != 0 && summary->Keys == 0) {
        return InputVerdictNoKey;
    }
    if ((kinds & INPUT_KIND_MOUSE) != 0 && summary->Pointers == 0) {
        return InputVerdictNoPointer;
    }
    return InputVerdictPass;
}

/** The text of a pass. A pass with one kind says that the other one was not checked. */
static const char*
__PassText(
    _In_ uint32_t kinds)
{
    switch (kinds) {
        case INPUT_KIND_KEYBOARD: return "PASS (keyboard only, no mouse was found)";
        case INPUT_KIND_MOUSE:    return "PASS (mouse only, no keyboard was found)";
        default:                  return "PASS (keyboard and mouse)";
    }
}

const char*
InputVerdictText(
    _In_ enum InputVerdict verdict,
    _In_ uint32_t          kinds)
{
    switch (verdict) {
        case InputVerdictPass:      return __PassText(kinds);
        case InputVerdictNoDevice:  return "FAIL: no input device";
        case InputVerdictNoKind:    return "FAIL: no keyboard and no mouse among the input devices";
        case InputVerdictNoKey:     return "FAIL: no key event";
        case InputVerdictNoPointer: return "FAIL: no pointer event";
    }
    return "FAIL: unknown verdict";
}

const char*
InputInstruction(
    _In_ uint32_t kinds)
{
    switch (kinds) {
        case INPUT_KIND_KEYBOARD:
            return "press a, shift+a, Home and Delete on the keyboard";
        case INPUT_KIND_MOUSE:
            return "move the mouse up, press its left button and turn the wheel";
        case INPUT_KIND_KEYBOARD | INPUT_KIND_MOUSE:
            return "press a, shift+a, Home and Delete. Then move the mouse up, press its left button and turn the "
                   "wheel";
        default:
            return "plug in a keyboard or a mouse, none was found yet";
    }
}
