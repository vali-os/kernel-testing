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
 * Client reader test. A test program, never part of the normal system: it is
 * built by testing/client_reader_boot.py and only goes into its test images.
 * It checks that the start-up code reads the messages of the runtime's client
 * (librt/libcrt/client.c), in a console program and in a service.
 *
 * processd starts it with every other service of the ramdisk. It waits
 * CLIENTREADER_ARGUMENTS seconds, so the boot can finish. Then it starts the
 * console program (clientconsole.c) once for each mode and joins it. At last it
 * makes the waits of waits.c itself.
 *
 * Result lines:
 *   clientreader: process <id> (<mode>) returned <exit code>
 *   clientreader: PASS <console calls|console openfile|service>
 *   clientreader: PASS all   the last line of a run that worked
 *   clientreader: FAIL ...   what failed. "FAIL <n> steps" is the last line
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/services/process.h>
#include <os/usched/job.h>
#include <stdlib.h>

#include "waits.h"

#ifndef CLIENTREADER_ARGUMENTS
#define CLIENTREADER_ARGUMENTS "5"
#endif

#define __CONSOLE_PATH    "/initfs/bin/clientconsole.run"
#define __CONSOLE_WAIT_MS (120U * 1000U)

// Runs the console program in one mode. Returns 0 when it returned 0.
static int
__RunConsole(
    _In_ const char* mode)
{
    OSProcessOptions_t* options;
    OSProcessIdentity_t identity;
    oserr_t             oserr;
    int                 exitCode = 0;

    options = OSProcessOptionsNew();
    if (options == NULL) {
        ERROR("clientreader: FAIL allocating the options of the console program");
        return -1;
    }
    OSProcessOptionsSetArguments(options, mode);

    oserr = OSProcessSpawn(__CONSOLE_PATH, options, &identity);
    OSProcessOptionsDelete(options);
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL starting %s: %u", __CONSOLE_PATH, oserr);
        return -1;
    }

    oserr = OSProcessJoin(identity.Process, __CONSOLE_WAIT_MS, &exitCode);
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL console %s (process %u) did not end: %u", mode, identity.Process, oserr);
        return -1;
    }

    NOTICE("clientreader: process %u (%s) returned %i", identity.Process, mode, exitCode);
    if (exitCode != 0) {
        ERROR("clientreader: FAIL console %s returned %i", mode, exitCode);
        return -1;
    }
    NOTICE("clientreader: PASS console %s", mode);
    return 0;
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    unsigned long seconds = strtoul(CLIENTREADER_ARGUMENTS, NULL, 10);
    int           failed = 0;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("clientreader: arguments \"%s\"", CLIENTREADER_ARGUMENTS);
    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("clientreader: FAIL waiting %lu seconds", seconds);
        return;
    }

    if (__RunConsole("calls") != 0) {
        failed++;
    }
    if (__RunConsole("openfile") != 0) {
        failed++;
    }
    if (ClientWaitsRun("the service") == OS_EOK) {
        NOTICE("clientreader: PASS service");
    } else {
        failed++;
    }

    if (failed != 0) {
        ERROR("clientreader: FAIL %i steps", failed);
    } else {
        NOTICE("clientreader: PASS all");
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("clientreader: FAIL queueing the test job");
    }
}
