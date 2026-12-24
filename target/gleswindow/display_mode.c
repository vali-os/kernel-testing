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
 * GLES window test: the mode of the window, from the display service. EGL does not tell
 * the refresh rate of a window. So the program asks the service itself, as a client of a
 * window system asks for the output of its window.
 *
 * It opens a read-only session next to the control session of EGL, reads the list of modes
 * of output 0, and closes the session again. Such a session needs no capability. The
 * calls are those of the display board test (testing/target/displayclient).
 */

#include <device_search.h>
#include <display_session.h>
#include <stdbool.h>

#include "gleswindow.h"

// The contract version of the session. Version 1 can read the modes.
#define __DISPLAY_VERSION 1U

/**
 * How far the start of the search for the display driver got. It is started once for the
 * whole program.
 */
enum __SearchStart {
    __SearchNotStarted = 0,
    __SearchRegistered,
    __SearchSubscribed
};

static struct DeviceSearch g_search = { .ProtocolId = SERVICE_CTT_DISPLAY_ID };
static enum __SearchStart  g_searchStart;

/** Finds the display driver. */
static oserr_t
__FindDisplay(
    _Out_ struct DisplayClientSession* session)
{
    oserr_t status;

    if (g_searchStart == __SearchNotStarted) {
        status = DeviceSearchStart(&g_search, 1U);
        if (status != OS_EOK) {
            return status;
        }
        g_searchStart = __SearchRegistered;
    }
    if (g_searchStart == __SearchRegistered) {
        status = DeviceSearchSubscribe();
        if (status != OS_EOK) {
            return status;
        }
        g_searchStart = __SearchSubscribed;
    }
    return DeviceSearchFind(&g_search, &session->DeviceId, &session->DriverId);
}

/**
 * @brief Finds the mode of a window in the list of output 0. The rule is the one of the
 * EGL platform (vali_display_read_mode in librt/mesa/src/vali/vali_display.c), which gives
 * a window the mode that is marked as preferred, and mode 0 when none is. So the mode of
 * the window's size with the mark is the one, and otherwise the first of that size. When
 * the list changed since the window was made, that is the best guess.
 * @param stepOut Receives the step that failed.
 */
static oserr_t
__FindMode(
    _In_  const struct DisplayClientSession* session,
    _In_  uint32_t                           width,
    _In_  uint32_t                           height,
    _Out_ struct GlesWindowMode*             modeOut,
    _Out_ const char**                       stepOut)
{
    struct ctt_displayoutputinfo output = { 0 };
    struct ctt_displaymode       mode = { 0 };
    oserr_t                      found = OS_ENOENT;
    oserr_t                      status;
    bool                         preferred;
    uint32_t                     i;

    *stepOut = "get_output";
    status = DisplayClientGetOutput(session, &output);
    if (status != OS_EOK) {
        return status;
    }

    *stepOut = "get_mode";
    for (i = 0; i < output.ModeCount; i++) {
        status = DisplayClientGetMode(session, i, &mode);
        if (status != OS_EOK) {
            return status;
        }
        if (mode.Width != width || mode.Height != height || mode.RefreshRate == 0) {
            continue;
        }
        preferred = (mode.Flags & DISPLAY_CLIENT_MODE_PREFERRED) != 0;
        if (preferred || found != OS_EOK) {
            modeOut->Index = i;
            modeOut->RefreshMillihertz = mode.RefreshRate;
            found = OS_EOK;
        }
        if (preferred) {
            break;
        }
    }
    *stepOut = "looking for a mode of the window's size";
    return found;
}

oserr_t
GlesWindowReadMode(
    _In_  uint32_t               width,
    _In_  uint32_t               height,
    _Out_ struct GlesWindowMode* modeOut,
    _Out_ const char**           stepOut)
{
    struct DisplayClientSession session = { 0 };
    oserr_t                     status;
    oserr_t                     closeStatus;

    *stepOut = "looking for the display driver";
    status = __FindDisplay(&session);
    if (status != OS_EOK) {
        return status;
    }

    *stepOut = "open of a read-only session";
    status = DisplayClientOpen(&session, __DISPLAY_VERSION, DISPLAY_CLIENT_READ_ONLY);
    if (status != OS_EOK) {
        return status;
    }

    // The session ends in every case. A failed close does not change the mode.
    status = __FindMode(&session, width, height, modeOut, stepOut);
    closeStatus = DisplayClientClose(&session);
    if (closeStatus != OS_EOK) {
        GlesWindowLog(GlesWindowWarning, "%s: closing the read-only display session failed: %u", GLES_WINDOW_PREFIX,
                      closeStatus);
    }
    return status;
}
