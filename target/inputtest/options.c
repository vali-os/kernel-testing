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
 * Input board test: what the image builder tells the program. See options.h.
 */

#include <stdlib.h>
#include <string.h>

#include "options.h"

bool
InputOptionsRead(
    _In_  const char*          line,
    _Out_ struct InputOptions* options)
{
    unsigned long seconds;
    char*         end;

    options->Seconds = INPUT_OPTIONS_SECONDS;
    options->Output = InputOutputSerial;
    if (line[0] == '\0') {
        return true;
    }

    // strtoul takes a sign and blanks as well.
    if (line[0] < '0' || line[0] > '9') {
        return false;
    }
    seconds = strtoul(line, &end, 10);
    if (seconds == 0 || seconds > INPUT_OPTIONS_SECONDS_MAX) {
        return false;
    }
    if (strcmp(end, " screen") == 0) {
        options->Output = InputOutputScreen;
    } else if (end[0] != '\0') {
        return false;
    }
    options->Seconds = (uint32_t)seconds;
    return true;
}
