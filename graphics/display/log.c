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
 * Display test log
 * - Stands in for the Vali log call. Prints each line, so a failing test
 *   shows what display-common logged, and counts the errors and warnings.
 */

#include <os/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include "fixture.h"

uint32_t g_displayTestErrors;
uint32_t g_displayTestWarnings;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_displayTestErrors++;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_displayTestWarnings++;
    }
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
}
