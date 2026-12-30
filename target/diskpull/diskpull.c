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
 * Uses a USB disk while it is pulled. A test program, never part of the normal
 * system: testing/usb_disk_boot.py builds it, puts it into its test image and
 * pulls the disk.
 *
 * It runs as a system service, so processd starts it from the initial
 * ramdisk during boot and hands it no command line. The arguments are built
 * into the program as one text line, DISKPULL_ARGUMENTS:
 *
 *   <rounds> <directory> <directory>
 *
 * The rounds take the two directories in turn, as the runner plugs the two
 * disks in in turn. In each round the program waits until the directory is there.
 * It opens one file and keeps it open. Then it writes and reads a second file over
 * and over, until a request fails because the runner has pulled the disk. After
 * that the open file must refuse a read, and the directory must go away.
 *
 * Result lines:
 *   diskpull: round <n> uses <directory>
 *   diskpull: round <n> <write or read> failed with <status> after <count> requests
 *   diskpull: PASS round <n>
 *   diskpull: PASS all
 *   diskpull: FAILED <step> <status>
 * where <step> is one of arguments, buffer, directory, open, fill, unplugged, held,
 * gone and close.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/handle.h>
#include <os/services/file.h>
#include <os/shm.h>
#include <os/usched/job.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DISKPULL_ARGUMENTS
#define DISKPULL_ARGUMENTS ""
#endif

// How long the program waits for a directory to come and to go, and how often it looks.
#define __DIRECTORY_WAIT_SECONDS 180
#define __GONE_WAIT_SECONDS      20
#define __POLL_US                200000U

// The size of one request, and of the file the requests go to. The size of the file does
// not change after it was written once, so no request allocates space.
#define __REQUEST_BYTES (64U * 1024U)
#define __FILE_REQUESTS 8U

// The most requests in one round. The disk is pulled long before.
#define __REQUEST_LIMIT 1000000U

#define __PATH_LENGTH 256U

/**
 * @brief The files of one round. Held is only opened, and read once after the pull.
 */
struct __RoundFiles {
    OSHandle_t Held;
    OSHandle_t Busy;
};

// Logs the one failure line of the program.
static void
__Failed(
    _In_ const char* step,
    _In_ oserr_t     oserr)
{
    ERROR("diskpull: FAILED %s %u", step, oserr);
}

// Waits until the directory can be opened, or with present false until it can not.
static oserr_t
__WaitForDirectory(
    _In_ const char*  directory,
    _In_ bool         present,
    _In_ unsigned int seconds)
{
    for (unsigned int i = 0; i < seconds * (1000000U / __POLL_US); i++) {
        OSHandle_t handle;
        oserr_t    oserr = OSOpenPath(directory, __FILE_DIRECTORY, 0, &handle);

        if (oserr == OS_EOK) {
            oserr = OSHandleRelease(&handle);
            if (oserr != OS_EOK) {
                return oserr;
            }
            if (present) {
                return OS_EOK;
            }
        } else if (!present) {
            return OS_EOK;
        }
        if (usched_job_sleep_us(__POLL_US) != 0) {
            return OS_EUNKNOWN;
        }
    }
    return OS_ETIMEOUT;
}

// Opens a file below the directory, and creates it if needed.
static oserr_t
__OpenFile(
    _In_  const char* directory,
    _In_  const char* name,
    _Out_ OSHandle_t* file)
{
    char path[__PATH_LENGTH];

    if (snprintf(path, sizeof(path), "%s/%s", directory, name) >= (int)sizeof(path)) {
        return OS_EINVALPARAMS;
    }
    return OSOpenPath(path, __FILE_CREATE | __FILE_BINARY | __FILE_READ_ACCESS | __FILE_WRITE_ACCESS,
                      FILE_PERMISSION_READ | FILE_PERMISSION_WRITE, file);
}

// Writes the whole file and reads it back, one request after the other. Returns the
// first error. requests counts the ones that worked, and writing tells what failed.
static oserr_t
__UseFile(
    _In_    OSHandle_t*   buffer,
    _In_    OSHandle_t*   file,
    _InOut_ unsigned int* requests,
    _Out_   bool*         writing)
{
    for (int pass = 0; pass < 2; pass++) {
        oserr_t oserr;

        *writing = pass == 0;
        oserr = OSSeekFile(file->ID, &(UInteger64_t) { .QuadPart = 0 });
        if (oserr != OS_EOK) {
            return oserr;
        }
        for (unsigned int i = 0; i < __FILE_REQUESTS; i++) {
            size_t transferred = 0;

            oserr = OSTransferFile(file->ID, buffer->ID, 0, *writing, __REQUEST_BYTES, &transferred);
            if (oserr != OS_EOK) {
                return oserr;
            }

            // A request that moved less must say so with an error.
            if (transferred != __REQUEST_BYTES) {
                ERROR("diskpull: a %s moved %u of %u bytes without an error", *writing ? "write" : "read",
                      (unsigned int)transferred, __REQUEST_BYTES);
                return OS_EINCOMPLETE;
            }
            (*requests)++;
        }
    }
    return OS_EOK;
}

// Uses the disk until it is pulled. Returns OS_EOK when the pull ended a request with an
// error and the file that was open all the time refuses a read. Logs its failure.
static oserr_t
__UseUntilPulled(
    _In_ unsigned int         round,
    _In_ const char*          directory,
    _In_ OSHandle_t*          buffer,
    _In_ struct __RoundFiles* files)
{
    unsigned int requests = 0;
    size_t       transferred = 0;
    bool         writing;
    oserr_t      oserr;

    // The first pass allocates the space, so it must work.
    oserr = __UseFile(buffer, &files->Busy, &requests, &writing);
    if (oserr != OS_EOK) {
        __Failed("fill", oserr);
        return oserr;
    }

    // The runner pulls the disk after this line.
    NOTICE("diskpull: round %u uses %s", round, directory);
    while (oserr == OS_EOK && requests < __REQUEST_LIMIT) {
        oserr = __UseFile(buffer, &files->Busy, &requests, &writing);
    }
    if (oserr == OS_EOK || oserr == OS_EINCOMPLETE) {
        __Failed("unplugged", oserr);
        return OS_ETIMEOUT;
    }
    NOTICE("diskpull: round %u %s failed with %u after %u requests", round, writing ? "write" : "read",
           oserr, requests);

    oserr = OSTransferFile(files->Held.ID, buffer->ID, 0, false, __REQUEST_BYTES, &transferred);
    if (oserr == OS_EOK) {
        __Failed("held", oserr);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Closes a file of the round. The mount of the file may be gone already. filed has
// closed the file then, so an error is only traced.
static void
__CloseFile(
    _In_ OSHandle_t* file)
{
    oserr_t oserr = OSHandleRelease(file);

    if (oserr != OS_EOK) {
        TRACE("diskpull: closing a file of the pulled disk gave %u", oserr);
    }
}

// One round on one directory. Logs its failure.
static oserr_t
__RunRound(
    _In_ unsigned int round,
    _In_ const char*  directory,
    _In_ OSHandle_t*  buffer)
{
    struct __RoundFiles files;
    oserr_t             oserr;

    oserr = __WaitForDirectory(directory, true, __DIRECTORY_WAIT_SECONDS);
    if (oserr != OS_EOK) {
        __Failed("directory", oserr);
        return oserr;
    }

    // The held file has contents, so a read of it has to reach the disk.
    oserr = __OpenFile(directory, "readme.txt", &files.Held);
    if (oserr != OS_EOK) {
        __Failed("open", oserr);
        return oserr;
    }
    oserr = __OpenFile(directory, "busy.bin", &files.Busy);
    if (oserr != OS_EOK) {
        __Failed("open", oserr);
        __CloseFile(&files.Held);
        return oserr;
    }

    oserr = __UseUntilPulled(round, directory, buffer, &files);
    __CloseFile(&files.Busy);
    __CloseFile(&files.Held);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __WaitForDirectory(directory, false, __GONE_WAIT_SECONDS);
    if (oserr != OS_EOK) {
        __Failed("gone", oserr);
        return oserr;
    }
    NOTICE("diskpull: PASS round %u", round);
    return OS_EOK;
}

static void
__DiskPullMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    static char  arguments[] = DISKPULL_ARGUMENTS;
    char*        text;
    char*        directories[2];
    char*        end = NULL;
    unsigned int rounds = 0;
    OSHandle_t   buffer;
    oserr_t      oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("diskpull: arguments \"%s\"", DISKPULL_ARGUMENTS);
    text = strtok(arguments, " ");
    directories[0] = strtok(NULL, " ");
    directories[1] = strtok(NULL, " ");
    if (text != NULL) {
        rounds = (unsigned int)strtoul(text, &end, 10);
    }
    if (rounds == 0 || *end != '\0' || directories[0] == NULL || directories[1] == NULL) {
        ERROR("diskpull: the arguments are not \"<rounds> <directory> <directory>\"");
        __Failed("arguments", OS_EINVALPARAMS);
        return;
    }

    oserr = SHMCreate(
        &(SHM_t) {
            .Flags = SHM_COMMIT,
            .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
            .Size = __REQUEST_BYTES
        },
        &buffer
    );
    if (oserr != OS_EOK) {
        __Failed("buffer", oserr);
        return;
    }

    for (unsigned int round = 1; round <= rounds; round++) {
        oserr = __RunRound(round, directories[(round - 1) % 2], &buffer);
        if (oserr != OS_EOK) {
            break;
        }
    }
    if (oserr == OS_EOK) {
        NOTICE("diskpull: PASS all");
    }

    oserr = OSHandleRelease(&buffer);
    if (oserr != OS_EOK) {
        __Failed("close", oserr);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the check runs in its own job.
    if (usched_job_queue(__DiskPullMain, NULL) == UUID_INVALID) {
        __Failed("arguments", OS_EOOM);
    }
}
