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
 * GLES compose test: the Vali entry. A test program, never part of the normal system.
 * testing/glescompose_build.py links it with Mesa's EGL.dll and GLESv2.dll, and
 * testing/sdtransfer_image.py (--program glescompose --prebuilt <file>) puts it into a test
 * image.
 *
 * It runs as a system service: processd starts every service in the initial ramdisk. The
 * executable is linked with the service entry of the C runtime
 * (-entry:__CrtServiceEntry), which calls ServiceInitialize below. Its lines go to the
 * system log, which syslogd prints on the serial console.
 */

#include <ddk/service/service.h>
#include <errno.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdarg.h>
#include <stdio.h>

#include <gleswindow.h>
#include "glescompose.h"

// The stack of the job that runs the test. Mesa's shader compiler is written
// for the 8 MiB of a Linux program's main thread, which is larger than the
// default job stack (USCHED_DEFAULT_STACK_SIZE).
#define __TEST_STACK_BYTES (8U * 1024U * 1024U)

// How long the program waits before it starts. During boot the drivers and services use the
// processor too, which would show in the numbers.
#define __QUIET_SECONDS 15U
#define __US_PER_SECOND 1000000U

static void
__LogLine(
    _In_ enum GlesComposeLevel level,
    _In_ const char*           line)
{
    switch (level) {
        case GlesComposeNotice:  NOTICE("%s", line); break;
        case GlesComposeWarning: WARNING("%s", line); break;
        case GlesComposeError:   ERROR("%s", line); break;
    }
}

void
GlesComposeLog(
    _In_ enum GlesComposeLevel level,
    _In_ const char*           format,
    ...)
{
    char    line[GLES_COMPOSE_LINE_BYTES + 1];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    __LogLine(level, line);
}

/**
 * The log function that display_mode.c of the GLES window test expects. That file is used as
 * it is, so its lines start with the prefix of the other program. The prefix of this one is
 * put in front.
 */
void
GlesWindowLog(
    _In_ enum GlesWindowLevel level,
    _In_ const char*          format,
    ...)
{
    static const enum GlesComposeLevel levels[] = {
        [GlesWindowNotice]  = GlesComposeNotice,
        [GlesWindowWarning] = GlesComposeWarning,
        [GlesWindowError]   = GlesComposeError
    };
    char    line[GLES_WINDOW_LINE_BYTES + 1];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    GlesComposeLog(levels[level], "%s: %s", GLES_COMPOSE_PREFIX, line);
}

oserr_t
GlesComposeNow(
    _Out_ uint64_t* microsecondsOut)
{
    OSTimestamp_t now;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &now);
    if (status != OS_EOK) {
        return status;
    }
    *microsecondsOut = (uint64_t)now.Seconds * __US_PER_SECOND + (uint64_t)now.Nanoseconds / 1000U;
    return OS_EOK;
}

oserr_t
GlesComposeReadRefresh(
    _In_  int          width,
    _In_  int          height,
    _Out_ uint32_t*    refreshOut,
    _Out_ const char** stepOut)
{
    struct GlesWindowMode mode = { 0 };
    oserr_t               status;

    status = GlesWindowReadMode((uint32_t)width, (uint32_t)height, &mode, stepOut);
    if (status != OS_EOK) {
        return status;
    }
    *refreshOut = mode.RefreshMillihertz;
    return OS_EOK;
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct GlesComposeResult result;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    GlesComposeLog(GlesComposeNotice, "%s: waiting for %u seconds until the system is quiet", GLES_COMPOSE_PREFIX,
                   __QUIET_SECONDS);
    if (usched_job_sleep_us((uint64_t)__QUIET_SECONDS * __US_PER_SECOND) != 0) {
        GlesComposeLog(GlesComposeWarning, "%s: the wait failed: %i, starting at once", GLES_COMPOSE_PREFIX, errno);
    }

    // The process stays alive after the last line, as the other board test programs do.
    GlesComposeRun(&result);
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    struct usched_job_parameters parameters;
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    usched_job_parameters_init(&parameters);
    parameters.stack_size = __TEST_STACK_BYTES;
    if (usched_job_queue3(__TestMain, NULL, &parameters) == UUID_INVALID) {
        GlesComposeLog(GlesComposeError, "%s: FAIL at start: the test job with a %u KiB stack could not be queued",
                       GLES_COMPOSE_PREFIX, __TEST_STACK_BYTES / 1024U);
    }
}
