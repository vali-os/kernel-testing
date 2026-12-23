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
 * The waits that the service and the console program of the client reader test
 * share (clientreader.c, clientconsole.c).
 */

#ifndef __CLIENTREADER_WAITS_H__
#define __CLIENTREADER_WAITS_H__

#include <os/osdefs.h>

/**
 * @brief Asks processd many times and waits for each answer. First every wait
 * uses the await flags 0, where the calling job reads the client itself. Then
 * such waits take turns with waits where the start-up code reads the answer.
 * A program whose start-up code keeps the execution unit hangs in here.
 *
 * @param name Name of the program, for its log lines.
 * @return OS_EOK, or the error of the first wait that failed.
 */
extern oserr_t
ClientWaitsRun(
    _In_ const char* name);

#endif //!__CLIENTREADER_WAITS_H__
