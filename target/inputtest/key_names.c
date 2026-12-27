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
 * Input board test: the names of the key codes. See key_names.h.
 */

#include <os/keycodes.h>
#include <stddef.h>

#include "key_names.h"

#define __NAME(code) [code] = #code

static const char* g_names[VK_KEYCOUNT] = {
    __NAME(VK_0), __NAME(VK_1), __NAME(VK_2), __NAME(VK_3), __NAME(VK_4), __NAME(VK_5), __NAME(VK_6),
    __NAME(VK_7), __NAME(VK_8), __NAME(VK_9), __NAME(VK_MULTIPLY), __NAME(VK_ADD), __NAME(VK_SEPARATOR),
    __NAME(VK_SUBTRACT), __NAME(VK_DECIMAL), __NAME(VK_DIVIDE), __NAME(VK_A), __NAME(VK_B), __NAME(VK_C),
    __NAME(VK_D), __NAME(VK_E), __NAME(VK_F), __NAME(VK_G), __NAME(VK_H), __NAME(VK_I), __NAME(VK_J),
    __NAME(VK_K), __NAME(VK_L), __NAME(VK_M), __NAME(VK_N), __NAME(VK_O), __NAME(VK_P), __NAME(VK_Q),
    __NAME(VK_R), __NAME(VK_S), __NAME(VK_T), __NAME(VK_U), __NAME(VK_V), __NAME(VK_W), __NAME(VK_X),
    __NAME(VK_Y), __NAME(VK_Z), __NAME(VK_TICK), __NAME(VK_BACKTICK), __NAME(VK_BACK), __NAME(VK_TAB),
    __NAME(VK_DOT), __NAME(VK_COMMA), __NAME(VK_SEMICOLON), __NAME(VK_CLEAR), __NAME(VK_ENTER),
    __NAME(VK_PAUSE), __NAME(VK_CAPSLOCK), __NAME(VK_HYPHEN), __NAME(VK_ESCAPE), __NAME(VK_SPACE),
    __NAME(VK_SLASH), __NAME(VK_BACKSLASH), __NAME(VK_APOSTROPHE), __NAME(VK_EQUAL), __NAME(VK_LBRACKET),
    __NAME(VK_RBRACKET), __NAME(VK_PAGEUP), __NAME(VK_PAGEDOWN), __NAME(VK_END), __NAME(VK_HOME),
    __NAME(VK_LEFT), __NAME(VK_UP), __NAME(VK_RIGHT), __NAME(VK_DOWN), __NAME(VK_SELECT), __NAME(VK_PRINT),
    __NAME(VK_EXECUTE), __NAME(VK_SNAPSHOT), __NAME(VK_INSERT), __NAME(VK_DELETE), __NAME(VK_HELP),
    __NAME(VK_NUMLOCK), __NAME(VK_SCROLL), __NAME(VK_LSHIFT), __NAME(VK_RSHIFT), __NAME(VK_LCONTROL),
    __NAME(VK_RCONTROL), __NAME(VK_LALT), __NAME(VK_RALT), __NAME(VK_LWIN), __NAME(VK_RWIN), __NAME(VK_APPS),
    __NAME(VK_F1), __NAME(VK_F2), __NAME(VK_F3), __NAME(VK_F4), __NAME(VK_F5), __NAME(VK_F6), __NAME(VK_F7),
    __NAME(VK_F8), __NAME(VK_F9), __NAME(VK_F10), __NAME(VK_F11), __NAME(VK_F12), __NAME(VK_F13),
    __NAME(VK_F14), __NAME(VK_F15), __NAME(VK_F16), __NAME(VK_F17), __NAME(VK_F18), __NAME(VK_F19),
    __NAME(VK_F20), __NAME(VK_F21), __NAME(VK_F22), __NAME(VK_F23), __NAME(VK_F24), __NAME(VK_BROWSER_BACK),
    __NAME(VK_BROWSER_FORWARD), __NAME(VK_BROWSER_REFRESH), __NAME(VK_BROWSER_STOP),
    __NAME(VK_BROWSER_SEARCH), __NAME(VK_BROWSER_FAVORITES), __NAME(VK_BROWSER_HOME), __NAME(VK_VOLUME_MUTE),
    __NAME(VK_VOLUME_DOWN), __NAME(VK_VOLUME_UP), __NAME(VK_MEDIA_NEXT_TRACK), __NAME(VK_MEDIA_PREV_TRACK),
    __NAME(VK_MEDIA_STOP), __NAME(VK_MEDIA_PLAY_PAUSE), __NAME(VK_LAUNCH_MAIL),
    __NAME(VK_LAUNCH_MEDIA_SELECT), __NAME(VK_LAUNCH_APP1), __NAME(VK_LAUNCH_APP2), __NAME(VK_POWER),
    __NAME(VK_WAKE), __NAME(VK_SLEEP), __NAME(VK_PLAY), __NAME(VK_ZOOM), __NAME(VK_LBUTTON),
    __NAME(VK_MBUTTON), __NAME(VK_RBUTTON), __NAME(VK_XBUTTON0), __NAME(VK_XBUTTON1), __NAME(VK_XBUTTON2),
    __NAME(VK_XBUTTON3), __NAME(VK_XBUTTON4), __NAME(VK_XBUTTON5), __NAME(VK_XBUTTON6), __NAME(VK_XBUTTON7)
};

const char*
InputKeyName(
    _In_ uint8_t keyCode)
{
    if (keyCode >= VK_KEYCOUNT || g_names[keyCode] == NULL) {
        return "unknown";
    }
    return g_names[keyCode];
}
