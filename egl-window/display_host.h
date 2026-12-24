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
 * Vali's side of the board program gleswindow on the host. The program's own code for the
 * display session (testing/target/displayclient/display_session.c) runs unchanged, with a
 * connection of its own to the real display-common. So it is refused what display-common
 * refuses to a read-only session. This file stands in for the rest:
 * - deviced: the search for the display driver (device_search.h), which finds the
 *   service of the machine or does not.
 * - The IPC client of the program (GetGrachtClient), and the event loop that reads its
 *   answers while a call waits.
 */

#ifndef __EGL_WINDOW_DISPLAY_HOST_H__
#define __EGL_WINDOW_DISPLAY_HOST_H__

#include "fixture.h"

/**
 * FindStatus: What the search for the driver returns. OS_EOK for the driver.
 * Change: Called before the program asks for the mode of its window, and Restore after
 *         it, or NULL. The mode list can change in between.
 * Reads: How often the program asked.
 */
struct DisplayHost {
    oserr_t  FindStatus;
    void     (*Change)(void);
    void     (*Restore)(void);
    uint32_t Reads;
};

extern struct DisplayHost g_displayHost;

/** @brief Connects the program's IPC client to the service of a machine that runs. */
void
DisplayHostStart(void);

/** @brief Disconnects it again. Every session that the program opened must be closed. */
void
DisplayHostStop(void);

#endif //!__EGL_WINDOW_DISPLAY_HOST_H__
