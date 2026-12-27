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
 * GLES compose test: the Linux entry, for the host test (testing/glescompose_test.py). It
 * runs the same steps as on Vali and writes each line to stdout, with the level in front:
 * "notice: ", "warning: " or "error: ". It returns 0 after a pass and 1 after a failure.
 * The shared memory, the jobs and the clock come from testing/glescompose_host.c.
 */

#include <stdarg.h>
#include <stdio.h>

#include "glescompose.h"

void
GlesComposeLog(
    _In_ enum GlesComposeLevel level,
    _In_ const char*           format,
    ...)
{
    static const char* levels[] = {
        [GlesComposeNotice]  = "notice",
        [GlesComposeWarning] = "warning",
        [GlesComposeError]   = "error"
    };
    char    line[GLES_COMPOSE_LINE_BYTES + 1];
    va_list arguments;

    // The same cut as on Vali, so the host test sees the lines a board would show.
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    printf("%s: %s\n", levels[level], line);
    fflush(stdout);
}

oserr_t
GlesComposeReadRefresh(
    _In_  int          width,
    _In_  int          height,
    _Out_ uint32_t*    refreshOut,
    _Out_ const char** stepOut)
{
    // A Linux program has no display service. The test goes on with 60 Hz.
    _CRT_UNUSED(width);
    _CRT_UNUSED(height);
    _CRT_UNUSED(refreshOut);
    *stepOut = "looking for a display service on Linux";
    return OS_ENOTSUPPORTED;
}

int
main(void)
{
    struct GlesComposeResult result;

    GlesComposeRun(&result);
    return result.Verdict == GlesComposePassed ? 0 : 1;
}
