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
 * Gives the transport of the display harness (testing/graphics/display/
 * mesa_transport.c) the clock of the machine. CMakeLists.txt includes this
 * header in front of that file.
 */

#ifndef __EGL_WINDOW_MACHINE_CLOCK_H__
#define __EGL_WINDOW_MACHINE_CLOCK_H__

#include <time.h>

int MachineClockGetTime(clockid_t clock, struct timespec* time);

#define clock_gettime MachineClockGetTime

#endif //!__EGL_WINDOW_MACHINE_CLOCK_H__
