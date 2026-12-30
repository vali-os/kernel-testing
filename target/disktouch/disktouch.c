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
 * Disk check after a driver ended. A test program, never part of the normal
 * system: testing/interrupt_qemu_test.py --disk-after-exit builds it and puts
 * it into its test image, next to the EDU self-test driver that ends with its
 * DMA open. It shows that the disk on the same PCI host still works after
 * that driver has ended.
 *
 * It runs as a system service, so processd starts it from the initial
 * ramdisk during boot and hands it no command line. The arguments are built
 * into the program as one text line, DISKTOUCH_ARGUMENTS:
 *
 *   <seconds> <mib> <directory>
 *
 * It waits <seconds>, which must be long enough for the EDU driver to have
 * ended, waits for <directory> to be mounted, writes a file of <mib> MiB with
 * a known pattern there, flushes it to the disk, reads it back and compares
 * every byte. For example "20 4 /data".
 *
 * Result lines:
 *   disktouch: PASS <bytes>
 *   disktouch: FAILED <step> <status>
 * where <step> is one of arguments, wait, directory, buffer, create, write,
 * flush, seek, read, compare and close.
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

#ifndef DISKTOUCH_ARGUMENTS
#define DISKTOUCH_ARGUMENTS ""
#endif

// How long the program waits for the directory to be mounted, the size of
// one transfer, and the longest path.
#define __DIRECTORY_WAIT_SECONDS 60
#define __REQUEST_BYTES          (64U * 1024U)
#define __PATH_LENGTH            256U

// The name of the file in the directory.
#define __FILE_NAME "disktouch.bin"

/**
 * @brief What the program is asked to do, read from DISKTOUCH_ARGUMENTS.
 * Seconds: how long to wait before the check. Bytes: the size of the file.
 * Directory: where the file goes.
 */
struct __DiskTouchArguments {
    unsigned long Seconds;
    size_t        Bytes;
    const char*   Directory;
};

// Logs the one failure line of the program.
static void
__Failed(
    _In_ const char* step,
    _In_ oserr_t     oserr)
{
    ERROR("disktouch: FAILED %s %u", step, oserr);
}

// Reads "<seconds> <mib> <directory>". Returns 0 on success.
static int
__ParseArguments(
    _In_  char*                        arguments,
    _Out_ struct __DiskTouchArguments* parsed)
{
    char*         seconds = strtok(arguments, " ");
    char*         mib = strtok(NULL, " ");
    char*         directory = strtok(NULL, " ");
    char*         end;
    unsigned long value;

    if (seconds == NULL || mib == NULL || directory == NULL || strtok(NULL, " ") != NULL) {
        return -1;
    }

    parsed->Seconds = strtoul(seconds, &end, 10);
    if (*end != '\0') {
        return -1;
    }

    value = strtoul(mib, &end, 10);
    if (*end != '\0' || value == 0 || value > 256) {
        return -1;
    }
    parsed->Bytes = (size_t)value * 1024U * 1024U;
    parsed->Directory = directory;
    return 0;
}

// The byte at index of the file.
static uint8_t
__PatternByte(
    _In_ size_t index)
{
    return (uint8_t)((index * 151U) + ((index >> 12) * 7U) + 0x5AU);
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

// Writes the pattern to the file in parts of __REQUEST_BYTES. Logs the
// failure and returns its status.
static oserr_t
__WritePattern(
    _In_ OSHandle_t* buffer,
    _In_ OSHandle_t* file,
    _In_ size_t      size)
{
    uint8_t* bytes = SHMBuffer(buffer);
    size_t   done = 0;
    size_t   transferred;
    oserr_t  oserr;

    while (done < size) {
        size_t part = size - done < __REQUEST_BYTES ? size - done : __REQUEST_BYTES;

        for (size_t i = 0; i < part; i++) {
            bytes[i] = __PatternByte(done + i);
        }
        transferred = 0;
        oserr = OSTransferFile(file->ID, buffer->ID, 0, true, part, &transferred);
        if (oserr != OS_EOK) {
            __Failed("write", oserr);
            return oserr;
        }
        if (transferred != part) {
            ERROR("disktouch: write at byte %u moved %u of %u bytes",
                  (unsigned)done, (unsigned)transferred, (unsigned)part);
            __Failed("write", OS_EINCOMPLETE);
            return OS_EINCOMPLETE;
        }
        done += part;
    }
    return OS_EOK;
}

// Reads the file back from its start and compares every byte with the
// pattern. Logs the failure and returns its status.
static oserr_t
__ReadAndCompare(
    _In_ OSHandle_t* buffer,
    _In_ OSHandle_t* file,
    _In_ size_t      size)
{
    uint8_t*     bytes = SHMBuffer(buffer);
    UInteger64_t start = { .QuadPart = 0 };
    size_t       done = 0;
    size_t       transferred;
    oserr_t      oserr;

    oserr = OSSeekFile(file->ID, &start);
    if (oserr != OS_EOK) {
        __Failed("seek", oserr);
        return oserr;
    }

    while (done < size) {
        size_t part = size - done < __REQUEST_BYTES ? size - done : __REQUEST_BYTES;

        transferred = 0;
        oserr = OSTransferFile(file->ID, buffer->ID, 0, false, part, &transferred);
        if (oserr != OS_EOK) {
            __Failed("read", oserr);
            return oserr;
        }
        if (transferred != part) {
            ERROR("disktouch: read at byte %u moved %u of %u bytes",
                  (unsigned)done, (unsigned)transferred, (unsigned)part);
            __Failed("read", OS_EINCOMPLETE);
            return OS_EINCOMPLETE;
        }
        for (size_t i = 0; i < part; i++) {
            if (bytes[i] != __PatternByte(done + i)) {
                ERROR("disktouch: byte %u reads 0x%x, expected 0x%x",
                      (unsigned)(done + i), bytes[i], __PatternByte(done + i));
                __Failed("compare", OS_EDEVFAULT);
                return OS_EDEVFAULT;
            }
        }
        done += part;
    }
    return OS_EOK;
}

// Writes, flushes, reads back and compares the file at path.
static oserr_t
__TouchFile(
    _In_ const char* path,
    _In_ size_t      size)
{
    OSHandle_t buffer;
    OSHandle_t file;
    oserr_t    oserr;
    oserr_t    closeStatus;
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
        __Failed("buffer", oserr);
        return oserr;
    }

    oserr = OSOpenPath(path, __FILE_CREATE | __FILE_TRUNCATE | __FILE_BINARY | __FILE_READ_ACCESS |
                       __FILE_WRITE_ACCESS, FILE_PERMISSION_READ | FILE_PERMISSION_WRITE, &file);
    if (oserr != OS_EOK) {
        __Failed("create", oserr);
        releaseStatus = OSHandleRelease(&buffer);
        if (releaseStatus != OS_EOK) {
            ERROR("disktouch: releasing the transfer buffer failed: %u", releaseStatus);
        }
        return oserr;
    }

    // The flush makes the writes reach the disk, so the disk does DMA after
    // the driver on its PCI host has ended.
    oserr = __WritePattern(&buffer, &file, size);
    if (oserr == OS_EOK) {
        oserr = OSFlushFile(file.ID);
        if (oserr != OS_EOK) {
            __Failed("flush", oserr);
        }
    }
    if (oserr == OS_EOK) {
        oserr = __ReadAndCompare(&buffer, &file, size);
    }

    closeStatus = OSHandleRelease(&file);
    if (closeStatus != OS_EOK) {
        __Failed("close", closeStatus);
        if (oserr == OS_EOK) {
            oserr = closeStatus;
        }
    }
    releaseStatus = OSHandleRelease(&buffer);
    if (releaseStatus != OS_EOK) {
        ERROR("disktouch: releasing the transfer buffer failed: %u", releaseStatus);
    }
    return oserr;
}

static void
__DiskTouchMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    static char                 arguments[] = DISKTOUCH_ARGUMENTS;
    struct __DiskTouchArguments parsed;
    char                        path[__PATH_LENGTH];
    oserr_t                     oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("disktouch: arguments \"%s\"", DISKTOUCH_ARGUMENTS);
    if (__ParseArguments(arguments, &parsed)) {
        ERROR("disktouch: the arguments are not \"<seconds> <mib> <directory>\"");
        __Failed("arguments", OS_EINVALPARAMS);
        return;
    }

    if (usched_job_sleep_us((uint64_t)parsed.Seconds * 1000000U) != 0) {
        __Failed("wait", OS_EUNKNOWN);
        return;
    }

    oserr = __WaitForDirectory(parsed.Directory);
    if (oserr != OS_EOK) {
        __Failed("directory", oserr);
        return;
    }

    if (snprintf(path, sizeof(path), "%s/%s", parsed.Directory, __FILE_NAME) >= (int)sizeof(path)) {
        __Failed("arguments", OS_EINVALPARAMS);
        return;
    }

    NOTICE("disktouch: writing %u bytes to %s", (unsigned)parsed.Bytes, path);
    oserr = __TouchFile(path, parsed.Bytes);
    if (oserr == OS_EOK) {
        NOTICE("disktouch: PASS %u", (unsigned)parsed.Bytes);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the check runs in its own job.
    if (usched_job_queue(__DiskTouchMain, NULL) == UUID_INVALID) {
        __Failed("wait", OS_EOOM);
    }
}
