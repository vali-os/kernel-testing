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
 * GLES read-back test: the Vali entry. A test program, never part of the
 * normal system. testing/glesreadback_build.py links it with Mesa's static
 * libraries into one executable, and testing/sdtransfer_image.py
 * (--program glesreadback --prebuilt <file>) or testing/glesreadback_boot.py
 * put it into a test image.
 *
 * It runs as a system service: processd starts every service in the initial
 * ramdisk. The executable is linked with the service entry of the C runtime
 * (-entry:__CrtServiceEntry), and the image stores it as
 * /initfs/services/glesreadback.dll next to glesreadback.yaml, which is the
 * name processd starts. The service entry calls ServiceInitialize below.
 * Its lines go to the system log, which syslogd prints on the serial
 * console. Mesa's own lines go there too (src/util/log.c in librt/mesa).
 */

#include <ddk/service.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdarg.h>
#include <stdio.h>

#include "glesreadback.h"

// The stack of the job that runs the test. A job gets 16 KiB by default
// (usched_job_parameters_init in librt/libos/uthreads/job.c), and a stack
// that overflows writes into the heap below it: a job's stack is plain heap
// memory without a guard page. Mesa's shader compiler is written for the
// 8 MiB a Linux program's main thread gets, so the test job gets the same.
#define __TEST_STACK_BYTES (8U * 1024U * 1024U)

void
GlesReadbackLog(
    _In_ enum GlesReadbackLevel level,
    _In_ const char*            format,
    ...)
{
    char    line[GLES_READBACK_LINE_BYTES + 1];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);

    switch (level) {
        case GlesReadbackNotice:  NOTICE("%s", line); break;
        case GlesReadbackWarning: WARNING("%s", line); break;
        case GlesReadbackError:   ERROR("%s", line); break;
    }
}

uint64_t
GlesReadbackNowMs(void)
{
    OSTimestamp_t now;

    if (OSGetTime(OSTimeSource_MONOTONIC, &now) != OS_EOK) {
        ERROR("%s: reading the monotonic clock failed", GLES_READBACK_PREFIX);
        return 0;
    }
    return (uint64_t)now.Seconds * 1000U + (uint64_t)now.Nanoseconds / 1000000U;
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct GlesReadbackResult result;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    // The process stays alive after the last line, as the other board test
    // programs do. Its exit would also run Mesa's exit handlers, which is
    // not what this test is about.
    GlesReadbackRun(&result);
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
        ERROR("%s: FAIL at start: the test job with a %u KiB stack could not be queued", GLES_READBACK_PREFIX,
              __TEST_STACK_BYTES / 1024U);
    }
}
