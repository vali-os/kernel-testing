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
 * Power system call test. A test program, never part of the normal system:
 * it is built by testing/power_boot.py and only goes into its test images.
 * It waits a while, so the boot can finish, then makes the power system
 * call (SystemPower) once and logs what it returned.
 *
 * It runs as a system service: processd starts every service in the initial
 * ramdisk and hands it no command line. The arguments are built into the
 * program as one text line, POWERTEST_ARGUMENTS, which the image builder
 * sets: the kind, then the number of seconds to wait first. For example:
 *
 *   off 5      turn the machine off after 5 seconds
 *   reboot 5   reset the machine after 5 seconds
 *   invalid 5  make the call with kind 0, which the kernel must refuse
 *
 * Its manifest (powertest.yaml) has the power-control capability. The
 * runner puts powertest-nocap.yaml in its place to check that the call is
 * refused without it.
 */

#include <ddk/power.h>
#include <ddk/service.h>
#include <ddk/utils.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <string.h>

#ifndef POWERTEST_ARGUMENTS
#define POWERTEST_ARGUMENTS ""
#endif

// How long the program keeps logging after a call that returned, so the
// runner sees that the system still runs.
#define __ALIVE_SECONDS 3

// The kind of each argument. "invalid" sends 0, which is no kind.
static const struct {
    const char*            Name;
    enum OSSystemPowerKind Kind;
} g_kinds[] = {
    { "off",     OSSYSTEMPOWER_OFF },
    { "reboot",  OSSYSTEMPOWER_REBOOT },
    { "invalid", (enum OSSystemPowerKind)0 },
};

// Names of the results the runner looks for.
static const char*
__ResultName(
    _In_ oserr_t oserr)
{
    switch (oserr) {
        case OS_EOK:          return "OS_EOK";
        case OS_EINVALPARAMS: return "OS_EINVALPARAMS";
        case OS_EPERMISSIONS: return "OS_EPERMISSIONS";
        default:              return "another error";
    }
}

// Reads "<kind> <seconds>". Returns 0 on success.
static int
__ParseArguments(
    _In_  char*                   arguments,
    _Out_ enum OSSystemPowerKind* kindOut,
    _Out_ const char**            nameOut,
    _Out_ unsigned long*          secondsOut)
{
    char* kind = strtok(arguments, " ");
    char* seconds = strtok(NULL, " ");
    char* end;

    if (kind == NULL || seconds == NULL || strtok(NULL, " ") != NULL) {
        return -1;
    }
    *secondsOut = strtoul(seconds, &end, 10);
    if (*end != '\0') {
        return -1;
    }
    for (size_t i = 0; i < sizeof(g_kinds) / sizeof(g_kinds[0]); i++) {
        if (strcmp(kind, g_kinds[i].Name) == 0) {
            *kindOut = g_kinds[i].Kind;
            *nameOut = g_kinds[i].Name;
            return 0;
        }
    }
    return -1;
}

static void
__PowerMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    static char            arguments[] = POWERTEST_ARGUMENTS;
    enum OSSystemPowerKind kind;
    const char*            name;
    unsigned long          seconds;
    oserr_t                oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("powertest: arguments \"%s\"", POWERTEST_ARGUMENTS);
    if (__ParseArguments(arguments, &kind, &name, &seconds)) {
        ERROR("powertest: FAIL the arguments are not \"<off|reboot|invalid> <seconds>\"");
        return;
    }

    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("powertest: FAIL waiting %lu seconds", seconds);
        return;
    }

    NOTICE("powertest: calling SystemPower(%s)", name);
    oserr = SystemPower(kind);
    NOTICE("powertest: SystemPower(%s) returned %u (%s)", name, oserr, __ResultName(oserr));

    // A call that returned must not have stopped the system.
    for (unsigned int i = 1; i <= __ALIVE_SECONDS; i++) {
        if (usched_job_sleep_us(1000000U) != 0) {
            ERROR("powertest: FAIL waiting after the call");
            return;
        }
        NOTICE("powertest: still running %u s after the call", i);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__PowerMain, NULL) == UUID_INVALID) {
        ERROR("powertest: FAIL queueing the test job");
    }
}
