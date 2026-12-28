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
 * Input board test: what the image builder tells the program.
 */

#ifndef __INPUTTEST_OPTIONS_H__
#define __INPUTTEST_OPTIONS_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

// How long the program listens when it is told nothing, and at most.
#define INPUT_OPTIONS_SECONDS     60U
#define INPUT_OPTIONS_SECONDS_MAX 3600U

/** Where a person reads the lines. */
enum InputOutput {
    // On a serial port. Every event gets a line, at trace level.
    InputOutputSerial,
    // On the screen that syslogd draws. It shows debug lines and up, and holds few lines. So
    // the lines are debug lines, and the moves of two seconds share one.
    InputOutputScreen
};

struct InputOptions {
    uint32_t         Seconds;
    enum InputOutput Output;
};

/**
 * @brief Reads the options from a line like "1200 screen": the seconds to listen, and then the
 * word screen or nothing. An empty line gives the defaults, INPUT_OPTIONS_SECONDS and a serial
 * port.
 * @return false when the line is something else. The options are the defaults then.
 */
__EXTERN bool
InputOptionsRead(
    _In_  const char*          line,
    _Out_ struct InputOptions* options);

#endif //!__INPUTTEST_OPTIONS_H__
