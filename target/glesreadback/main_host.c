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
 * GLES read-back test: the Linux entry, for the host test
 * (testing/glesreadback_test.py). It runs the same steps as on Vali and
 * writes each line to stdout, with the level in front: "notice: ",
 * "warning: " or "error: ". It returns 0 after a pass and 1 after a failure.
 */

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

#include "glesreadback.h"

void
GlesReadbackLog(
    _In_ enum GlesReadbackLevel level,
    _In_ const char*            format,
    ...)
{
    static const char* levels[] = {
        [GlesReadbackNotice]  = "notice",
        [GlesReadbackWarning] = "warning",
        [GlesReadbackError]   = "error"
    };
    char    line[GLES_READBACK_LINE_BYTES + 1];
    va_list arguments;

    // The same cut as on Vali, so the host test sees the lines a board
    // would show.
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    printf("%s: %s\n", levels[level], line);
    fflush(stdout);
}

uint64_t
GlesReadbackNowMs(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        fprintf(stderr, "%s: reading the monotonic clock failed\n", GLES_READBACK_PREFIX);
        return 0;
    }
    return (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
}

int
main(void)
{
    struct GlesReadbackResult result;

    GlesReadbackRun(&result);
    return result.Verdict == GlesReadbackPassed ? 0 : 1;
}
