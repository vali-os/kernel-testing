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
 * The console program of the client reader test. It has a main function, so it
 * gets the start-up code of a console program. clientreader.c starts it with
 * one of two arguments:
 *
 *   calls     read a file, close it, ask processd and make the waits of waits.c
 *   openfile  read a file and return from main without closing it, so the
 *             exit has to clean up while the client reader waits
 *
 * It returns 0 when everything worked. Only testing/client_reader_boot.py
 * builds it.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <os/services/lookup.h>
#include <os/services/process.h>
#include <os/usched/job.h>
#include <stdio.h>
#include <string.h>

#include "waits.h"

// A file of every system disk, and how many bytes are asked for. The file must be
// smaller than that, so one read reaches its end. The runner compares the size and
// the sum of the bytes with the file.
#define __FILE_PATH         "/data/system/services/netd.yaml"
#define __READ_BYTES        1024
#define __FILE_WAIT_MS      10000
#define __FILE_WAIT_SECONDS 60

// Opens the file. The disk can be mounted a while after filed started.
static FILE*
__OpenFile(void)
{
    FILE*   file;
    oserr_t oserr;

    oserr = OSServiceWaitForFile(__FILE_WAIT_MS);
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL filed did not appear: %u", oserr);
        return NULL;
    }

    for (int i = 0; i < __FILE_WAIT_SECONDS; i++) {
        file = fopen(__FILE_PATH, "rb");
        if (file != NULL) {
            return file;
        }
        if (usched_job_sleep_us(1000000U) != 0) {
            break;
        }
    }
    ERROR("clientreader: FAIL opening %s: errno %i", __FILE_PATH, errno);
    return NULL;
}

// Reads the whole file with one fread and logs how many bytes it returned and
// their sum. fread must return fewer bytes than asked for and set the end of file
// flag. It once counted bytes twice when it reached the end.
static int
__ReadFile(
    _In_ FILE* file)
{
    unsigned char data[__READ_BYTES];
    unsigned int  sum = 0;
    size_t        count;

    count = fread(data, 1, sizeof(data), file);
    if (count == 0 || count >= sizeof(data) || ferror(file)) {
        ERROR("clientreader: FAIL reading %s: %u bytes, errno %i", __FILE_PATH, (unsigned int)count, errno);
        return -1;
    }
    if (!feof(file)) {
        ERROR("clientreader: FAIL reading %s: no end of file after %u bytes", __FILE_PATH, (unsigned int)count);
        return -1;
    }

    for (size_t i = 0; i < count; i++) {
        sum += data[i];
    }
    NOTICE("clientreader: read %s bytes=%u sum=%u", __FILE_PATH, (unsigned int)count, sum);
    return 0;
}

static int
__RunCalls(
    _In_ FILE* file)
{
    char    name[64];
    oserr_t oserr;

    if (fclose(file) != 0) {
        ERROR("clientreader: FAIL closing %s: errno %i", __FILE_PATH, errno);
        return 1;
    }

    oserr = OSProcessCurrentName(name, sizeof(name));
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL asking for the process name: %u", oserr);
        return 1;
    }
    NOTICE("clientreader: the process name is %s", name);
    return ClientWaitsRun("the console program") == OS_EOK ? 0 : 1;
}

int main(int argc, char** argv)
{
    const char* mode = argc > 0 ? argv[argc - 1] : "";
    FILE*       file;

    if (strcmp(mode, "calls") != 0 && strcmp(mode, "openfile") != 0) {
        ERROR("clientreader: FAIL the argument is \"%s\"", mode);
        return 2;
    }

    file = __OpenFile();
    if (file == NULL || __ReadFile(file) != 0) {
        return 1;
    }

    // The file stays open here on purpose.
    if (strcmp(mode, "openfile") == 0) {
        return 0;
    }
    return __RunCalls(file);
}
