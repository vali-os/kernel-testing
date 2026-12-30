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
 *   shutdown 5 /storage/vali-data
 *              after 5 seconds, write the files of g_files into the
 *              directory without flushing them, then run the shutdown tool
 *              (/initfs/bin/shutdown.run), which asks powerd to turn the
 *              machine off. powerd asks filed to unmount every filesystem,
 *              deviced to stop every driver, and then makes the power call.
 *              The runner checks the files on the disk image afterwards.
 *   shutdown 5 the same without the files, for a system without a data disk
 *   shutdown-reboot 5
 *              run the shutdown tool with -r, so powerd resets the machine
 *
  * Its manifest (powertest.yaml) has the power-control capability, which the
 * kinds that make the power call themselves need. The runner puts
 * powertest-nocap.yaml in its place to check that the call is refused
 * without it, and for the shutdown kinds, which need no capability, as powerd
 * holds it.
 */

#include <ddk/system/power.h>
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <internal/_utils.h>
#include <os/handle.h>
#include <os/services/file.h>
#include <os/services/lookup.h>
#include <os/services/process.h>
#include <os/shm.h>
#include <os/usched/job.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#ifndef POWERTEST_ARGUMENTS
#define POWERTEST_ARGUMENTS ""
#endif

// How long the program keeps logging after a call that returned, so the
// runner sees that the system still runs.
#define __ALIVE_SECONDS 3

// The shutdown kinds: how long it waits for the directory to appear, the size
// of one write request, and the longest path.
#define __DIRECTORY_WAIT_SECONDS 60
#define __REQUEST_BYTES          (64U * 1024U)
#define __PATH_LENGTH            256U

// The shutdown tool (apps/shutdown.c). The runner adds it to the ramdisk, as
// the system disk carries no programs, and a Raspberry Pi on QEMU has no disk.
#define __SHUTDOWN_TOOL_PATH     "/initfs/bin/shutdown.run"

// How long powertest waits for the tool. A shutdown that works never lets
// the tool return. powerd waits up to 60 s for filed and 120 s for deviced.
#define __SHUTDOWN_TOOL_WAIT_MS  (300U * 1000U)

// The files the shutdown kind writes: less than a sector, one page, and
// several requests with an odd end. testing/power_boot.py has the same
// table and the same pattern.
static const struct {
    const char* Name;
    size_t      Size;
    unsigned    Seed;
} g_files[] = {
    { "shutdown-small.bin", 300,    1 },
    { "shutdown-page.bin",  4096,   2 },
    { "shutdown-large.bin", 200003, 3 },
};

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
        case OS_ETIMEOUT:     return "OS_ETIMEOUT";
        default:              return "another error";
    }
}

// Reads "<kind> <seconds>", "shutdown <seconds> [directory]" or
// "shutdown-reboot <seconds>". The two shutdown kinds run the shutdown tool,
// which asks powerd. toolArgumentsOut is then the tool's command line, and
// NULL for the kinds that make the power system call themselves. Without a
// directory no files are written. Returns 0 on success.
static int
__ParseArguments(
    _In_  char*                   arguments,
    _Out_ enum OSSystemPowerKind* kindOut,
    _Out_ const char**            nameOut,
    _Out_ unsigned long*          secondsOut,
    _Out_ const char**            directoryOut,
    _Out_ const char**            toolArgumentsOut)
{
    char* kind = strtok(arguments, " ");
    char* seconds = strtok(NULL, " ");
    char* end;

    *directoryOut = NULL;
    *toolArgumentsOut = NULL;
    if (kind == NULL || seconds == NULL) {
        return -1;
    }
    if (strcmp(kind, "shutdown") == 0) {
        *directoryOut = strtok(NULL, " ");
        *toolArgumentsOut = "";
        kind = "off";
    } else if (strcmp(kind, "shutdown-reboot") == 0) {
        *toolArgumentsOut = "-r";
        kind = "reboot";
    }
    if (strtok(NULL, " ") != NULL) {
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

// The byte at index of a file. testing/power_boot.py computes the same.
static uint8_t
__PatternByte(
    _In_ uint64_t index,
    _In_ unsigned seed)
{
    return (uint8_t)((index * 167U) + ((index >> 11) * 13U) + (seed * 29U));
}

// Waits until the data disk is mounted at directory.
static oserr_t
__WaitForDirectory(
    _In_ const char* directory)
{
    OSHandle_t handle;
    oserr_t    oserr = OS_ENOENT;

    for (unsigned int i = 0; i < __DIRECTORY_WAIT_SECONDS; i++) {
        oserr = OSOpenPath(directory, __FILE_DIRECTORY, 0, &handle);
        if (oserr == OS_EOK) {
            return OSHandleRelease(&handle);
        }
        if (usched_job_sleep_us(1000000U) != 0) {
            return OS_EUNKNOWN;
        }
    }
    return oserr;
}

// Writes one file with its pattern and closes it, without a flush, so only
// the shutdown's unmount makes it reach the disk for sure.
static oserr_t
__WriteFile(
    _In_ OSHandle_t* buffer,
    _In_ const char* path,
    _In_ size_t      size,
    _In_ unsigned    seed)
{
    uint8_t*   bytes = SHMBuffer(buffer);
    OSHandle_t file;
    size_t     done = 0;
    size_t     transferred;
    oserr_t    oserr;
    oserr_t    closeStatus;

    oserr = OSOpenPath(path, __FILE_CREATE | __FILE_TRUNCATE | __FILE_BINARY | __FILE_READ_ACCESS |
                       __FILE_WRITE_ACCESS, FILE_PERMISSION_READ | FILE_PERMISSION_WRITE, &file);
    if (oserr != OS_EOK) {
        ERROR("powertest: FAIL creating %s: %u", path, oserr);
        return oserr;
    }
    while (done < size && oserr == OS_EOK) {
        size_t part = size - done < __REQUEST_BYTES ? size - done : __REQUEST_BYTES;

        for (size_t i = 0; i < part; i++) {
            bytes[i] = __PatternByte(done + i, seed);
        }
        transferred = 0;
        oserr = OSTransferFile(file.ID, buffer->ID, 0, true, part, &transferred);
        if (oserr != OS_EOK) {
            ERROR("powertest: FAIL writing %s at byte %u: %u", path, (unsigned)done, oserr);
        } else if (transferred != part) {
            ERROR("powertest: FAIL writing %s at byte %u moved %u of %u bytes", path, (unsigned)done,
                  (unsigned)transferred, (unsigned)part);
            oserr = OS_EINCOMPLETE;
        }
        done += transferred;
    }
    closeStatus = OSHandleRelease(&file);
    if (closeStatus != OS_EOK) {
        ERROR("powertest: FAIL closing %s: %u", path, closeStatus);
        if (oserr == OS_EOK) {
            oserr = closeStatus;
        }
    }
    if (oserr == OS_EOK) {
        NOTICE("powertest: wrote %s %u bytes", path, (unsigned)size);
    }
    return oserr;
}

// Writes every file of g_files into directory.
static oserr_t
__WriteFiles(
    _In_ const char* directory)
{
    OSHandle_t buffer;
    char       path[__PATH_LENGTH];
    oserr_t    oserr;
    oserr_t    releaseStatus;

    oserr = SHMCreate(
        &(SHM_t) {
            .Flags = SHM_COMMIT,
            .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
            .Size = __REQUEST_BYTES
        },
        &buffer
    );
    if (oserr != OS_EOK) {
        ERROR("powertest: FAIL creating the transfer buffer: %u", oserr);
        return oserr;
    }
    for (size_t i = 0; i < sizeof(g_files) / sizeof(g_files[0]) && oserr == OS_EOK; i++) {
        if (snprintf(path, sizeof(path), "%s/%s", directory, g_files[i].Name) >= (int)sizeof(path)) {
            ERROR("powertest: FAIL the path of %s is too long", g_files[i].Name);
            oserr = OS_EINVALPARAMS;
            break;
        }
        oserr = __WriteFile(&buffer, path, g_files[i].Size, g_files[i].Seed);
    }
    releaseStatus = OSHandleRelease(&buffer);
    if (releaseStatus != OS_EOK) {
        ERROR("powertest: FAIL releasing the transfer buffer: %u", releaseStatus);
    }
    return oserr;
}

// Runs the shutdown tool and waits for it. A shutdown that works turns the
// machine off or resets it before the tool returns, so returning at all
// means the shutdown was refused or failed.
static void
__RunShutdownTool(
    _In_ const char* arguments)
{
    OSProcessIdentity_t identity;
    OSProcessOptions_t* options;
    oserr_t             oserr;
    int                 exitCode = 0;

    options = OSProcessOptionsNew();
    if (options == NULL) {
        ERROR("powertest: FAIL allocating the options of the shutdown tool");
        return;
    }
    OSProcessOptionsSetArguments(options, arguments);

    NOTICE("powertest: running %s \"%s\"", __SHUTDOWN_TOOL_PATH, arguments);
    oserr = OSProcessSpawn(__SHUTDOWN_TOOL_PATH, options, &identity);
    OSProcessOptionsDelete(options);
    if (oserr != OS_EOK) {
        ERROR("powertest: FAIL starting the shutdown tool: %u", oserr);
        return;
    }

    oserr = OSProcessJoin(identity.Process, __SHUTDOWN_TOOL_WAIT_MS, &exitCode);
    if (oserr != OS_EOK) {
        ERROR("powertest: FAIL waiting for the shutdown tool: %u", oserr);
        return;
    }
    ERROR("powertest: FAIL the shutdown tool returned %i", exitCode);
}

// The shutdown kinds: the files, when a directory is given, then the shutdown
// tool, which asks powerd. powerd unmounts the filesystems, stops the drivers
// and makes the power system call.
static void
__WriteAndShutdown(
    _In_ const char* directory,
    _In_ const char* toolArguments)
{
    oserr_t oserr;

    if (directory != NULL) {
        oserr = __WaitForDirectory(directory);
        if (oserr != OS_EOK) {
            ERROR("powertest: FAIL %s did not appear: %u", directory, oserr);
            return;
        }
        oserr = __WriteFiles(directory);
        if (oserr != OS_EOK) {
            return;
        }
    }
    __RunShutdownTool(toolArguments);
}

static void
__PowerMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    static char            arguments[] = POWERTEST_ARGUMENTS;
    enum OSSystemPowerKind kind;
    const char*            name;
    const char*            directory;
    const char*            toolArguments;
    unsigned long          seconds;
    oserr_t                oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("powertest: arguments \"%s\"", POWERTEST_ARGUMENTS);
    if (__ParseArguments(arguments, &kind, &name, &seconds, &directory, &toolArguments)) {
        ERROR("powertest: FAIL the arguments are not \"<off|reboot|invalid> <seconds>\", "
              "\"shutdown <seconds> [directory]\" or \"shutdown-reboot <seconds>\"");
        return;
    }

    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("powertest: FAIL waiting %lu seconds", seconds);
        return;
    }

    // The shutdown kinds leave the power call to powerd. When they return,
    // the shutdown failed, and the runner reads the log.
    if (toolArguments != NULL) {
        __WriteAndShutdown(directory, toolArguments);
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
