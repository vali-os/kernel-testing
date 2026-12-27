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
 *   calls     read a file, close it, push a character back to it, write a file
 *             and read it back, change one byte of it, seek in it, append to a
 *             file, lose data in fclose, let the kernel read and write structures
 *             that lie in two mappings, ask processd and make the waits of waits.c
 *   openfile  read a file and return from main without closing it, so the
 *             exit has to clean up while the client reader waits
 *
 * It returns 0 when everything worked. Only testing/client_reader_boot.py
 * builds it.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <os/memory.h>
#include <os/services/lookup.h>
#include <os/services/process.h>
#include <os/shm.h>
#include <os/usched/job.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "waits.h"

// A file of every system disk, and how many bytes are asked for. The file must be
// smaller than that, so one read reaches its end. The runner compares the size and
// the sum of the bytes with the file.
#define __FILE_PATH         "/data/system/services/netd.yaml"
#define __READ_BYTES        1024
#define __FILE_WAIT_MS      10000

// The file that is written, and its size. It is larger than the buffer that libc
// gives a file (64 KiB), and the first write is small. So the second write has to
// fill the buffer, write it out and go on.
#define __WRITE_PATH        "/data/clientreader.bin"
#define __WRITE_BYTES       70003
#define __FIRST_WRITE_BYTES 100

// The file that is appended to, its size before that, and the bytes that are added.
#define __APPEND_PATH       "/data/clientreader-append.bin"
#define __APPEND_START      10
#define __APPEND_BYTES      5

// How often an open of these files is tried again, and the time between two tries.
#define __REOPEN_LIMIT      50
#define __REOPEN_DELAY_US   100000U
#define __FILE_WAIT_SECONDS 60

// How many mappings of one page are made to find two that lie next to each other, and
// the size of the buffer that the kernel is asked for with a structure in both. The size
// is not a whole number of pages, so no other value can be taken for it.
#define __MAPPING_LIMIT     32
#define __SHARED_BYTES      5003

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

// Pushes a character back before the first read of the file. It must be the next
// one that is read, with the file behind it. Then the same after a read.
static int
__CheckPushBack(void)
{
    FILE* file = __OpenFile();
    int   first;
    int   second;
    int   pushed;
    int   next;

    if (file == NULL) {
        return -1;
    }

    if (ungetc('#', file) != '#') {
        ERROR("clientreader: FAIL pushing back to a file that was just opened: errno %i", errno);
        (void)fclose(file);
        return -1;
    }
    pushed = fgetc(file);
    first = fgetc(file);
    if (pushed != '#' || first == EOF || ungetc(first, file) != first) {
        ERROR("clientreader: FAIL read %i for the character pushed back, then %i, errno %i", pushed, first, errno);
        (void)fclose(file);
        return -1;
    }
    next = fgetc(file);
    second = fgetc(file);
    if (fclose(file) != 0) {
        ERROR("clientreader: FAIL closing %s: errno %i", __FILE_PATH, errno);
        return -1;
    }

    // Compare with a stream that nothing was pushed back to.
    file = __OpenFile();
    if (file == NULL) {
        return -1;
    }
    if (next != first || fgetc(file) != first || fgetc(file) != second) {
        ERROR("clientreader: FAIL the bytes after the character pushed back are %i, %i, %i", first, next, second);
        (void)fclose(file);
        return -1;
    }
    if (fclose(file) != 0) {
        ERROR("clientreader: FAIL closing %s: errno %i", __FILE_PATH, errno);
        return -1;
    }
    NOTICE("clientreader: characters pushed back were read again");
    return 0;
}

// What the file at __WRITE_PATH must hold. Too large for the stack of a job.
static unsigned char g_written[__WRITE_BYTES];

// Opens the file that was just closed. filed closes its own side later, when it
// learns that the handle is gone. Until then it refuses the open with EACCES.
static FILE*
__OpenWritten(
    _In_ const char* path,
    _In_ const char* mode)
{
    FILE* file = fopen(path, mode);

    for (int i = 0; i < __REOPEN_LIMIT && file == NULL && errno == EACCES; i++) {
        WARNING("clientreader: open of %s refused, retry %i", path, i + 1);
        if (usched_job_sleep_us(__REOPEN_DELAY_US) != 0) {
            break;
        }
        file = fopen(path, mode);
    }
    return file;
}

// Reads the whole file at __WRITE_PATH and compares it with g_written.
static int
__CheckContent(void)
{
    static unsigned char data[__WRITE_BYTES + 1];
    FILE*                file;
    size_t               count;

    file = __OpenWritten(__WRITE_PATH, "rb");
    if (file == NULL) {
        ERROR("clientreader: FAIL opening %s: errno %i", __WRITE_PATH, errno);
        return -1;
    }
    count = fread(data, 1, sizeof(data), file);
    if (fclose(file) != 0 || count != sizeof(g_written) || memcmp(data, g_written, sizeof(g_written)) != 0) {
        ERROR("clientreader: FAIL reading %s back: %u bytes, errno %i", __WRITE_PATH, (unsigned int)count, errno);
        return -1;
    }
    return 0;
}

// Writes a file with two calls and reads it back.
static int
__CheckWrite(void)
{
    FILE*  file;
    size_t first;
    size_t rest;

    for (size_t i = 0; i < sizeof(g_written); i++) {
        g_written[i] = (unsigned char)(i * 7 + i / 256);
    }

    file = fopen(__WRITE_PATH, "wb");
    if (file == NULL) {
        ERROR("clientreader: FAIL creating %s: errno %i", __WRITE_PATH, errno);
        return -1;
    }
    first = fwrite(g_written, 1, __FIRST_WRITE_BYTES, file);
    rest = fwrite(&g_written[__FIRST_WRITE_BYTES], 1, sizeof(g_written) - __FIRST_WRITE_BYTES, file);
    if (fclose(file) != 0 || first + rest != sizeof(g_written)) {
        ERROR("clientreader: FAIL writing %s: %u and %u bytes, errno %i", __WRITE_PATH,
              (unsigned int)first, (unsigned int)rest, errno);
        return -1;
    }
    if (__CheckContent() != 0) {
        return -1;
    }
    NOTICE("clientreader: wrote %s and read it back bytes=%u", __WRITE_PATH, (unsigned int)sizeof(g_written));
    return 0;
}

// Reads one byte of the file, seeks in place and writes one byte. Only the second
// byte of the file may change.
static int
__CheckUpdate(void)
{
    FILE*  file;
    int    first;
    int    status;
    size_t count;

    file = __OpenWritten(__WRITE_PATH, "r+b");
    if (file == NULL) {
        ERROR("clientreader: FAIL opening %s for update: errno %i", __WRITE_PATH, errno);
        return -1;
    }
    g_written[1] ^= 0xFF;
    first = fgetc(file);
    status = fseek(file, 0, SEEK_CUR);
    count = fwrite(&g_written[1], 1, 1, file);
    if (fclose(file) != 0 || first != g_written[0] || status != 0 || count != 1) {
        ERROR("clientreader: FAIL changing %s: read %i, seek %i, wrote %u, errno %i", __WRITE_PATH,
              first, status, (unsigned int)count, errno);
        return -1;
    }

    if (__CheckContent() != 0) {
        return -1;
    }
    NOTICE("clientreader: changed one byte of %s", __WRITE_PATH);
    return 0;
}

// Seeks to places behind the stream buffer, which holds the first 64 KiB of the file
// after the first read.
static int
__CheckSeek(void)
{
    static const struct {
        long Offset;
        int  Origin;
        long Target;
    } seeks[] = {
        { 65536 + 10, SEEK_SET, 65536 + 10 },
        { -20000,     SEEK_END, __WRITE_BYTES - 20000 },
        { 5,          SEEK_SET, 5 },
        { 65536 + 20, SEEK_CUR, 65536 + 26 },
    };
    FILE* file = __OpenWritten(__WRITE_PATH, "rb");

    if (file == NULL) {
        ERROR("clientreader: FAIL opening %s: errno %i", __WRITE_PATH, errno);
        return -1;
    }

    // The offset of the last entry counts from the byte after the one read before.
    (void)fgetc(file);
    for (size_t i = 0; i < sizeof(seeks) / sizeof(seeks[0]); i++) {
        int  status = fseek(file, seeks[i].Offset, seeks[i].Origin);
        long position = ftell(file);
        int  byte = fgetc(file);

        if (status != 0 || position != seeks[i].Target || byte != g_written[seeks[i].Target]) {
            ERROR("clientreader: FAIL seek %u in %s: status %i, position %i, byte %i, errno %i", (unsigned int)i,
                  __WRITE_PATH, status, (int)position, byte, errno);
            (void)fclose(file);
            return -1;
        }
    }
    if (fclose(file) != 0) {
        ERROR("clientreader: FAIL closing %s: errno %i", __WRITE_PATH, errno);
        return -1;
    }
    NOTICE("clientreader: every seek reached its byte");
    return 0;
}

// Seeks after a character was pushed back. The seek starts one byte before the
// position of the last read, and the character must be gone.
static int
__CheckSeekAfterPushBack(void)
{
    FILE* file = __OpenWritten(__WRITE_PATH, "rb");
    int   other = g_written[2] ^ 0xFF;
    int   pushed;
    int   status;
    int   first;
    int   second;

    if (file == NULL) {
        ERROR("clientreader: FAIL opening %s: errno %i", __WRITE_PATH, errno);
        return -1;
    }

    for (int i = 0; i < 3; i++) {
        (void)fgetc(file);
    }
    pushed = ungetc(other, file);
    status = fseek(file, -1, SEEK_CUR);
    first = fgetc(file);
    second = fgetc(file);
    if (fclose(file) != 0 || pushed != other || status != 0 || first != g_written[1] || second != g_written[2]) {
        ERROR("clientreader: FAIL seek after ungetc: ungetc %i, seek %i, bytes %i and %i, errno %i",
              pushed, status, first, second, errno);
        return -1;
    }
    return 0;
}

// Appends to a file. The position counts the bytes that are not in the file yet. A
// seek moves the reads, and the writes still go to the end.
static int
__CheckAppend(void)
{
    unsigned char data[__APPEND_START + 2 * __APPEND_BYTES + 1];
    FILE*         file;
    size_t        count;
    size_t        written;
    long          position;
    long          end;
    int           status;
    int           first;

    file = fopen(__APPEND_PATH, "wb");
    if (file == NULL) {
        ERROR("clientreader: FAIL creating %s: errno %i", __APPEND_PATH, errno);
        return -1;
    }
    count = fwrite(g_written, 1, __APPEND_START, file);
    if (fclose(file) != 0 || count != __APPEND_START) {
        ERROR("clientreader: FAIL writing %s: %u bytes, errno %i", __APPEND_PATH, (unsigned int)count, errno);
        return -1;
    }

    file = __OpenWritten(__APPEND_PATH, "a+b");
    if (file == NULL) {
        ERROR("clientreader: FAIL opening %s to append: errno %i", __APPEND_PATH, errno);
        return -1;
    }
    count = fwrite(g_written, 1, __APPEND_BYTES, file);
    position = ftell(file);
    status = fseek(file, 0, SEEK_SET);
    first = fgetc(file);
    written = fwrite(&g_written[__APPEND_BYTES], 1, __APPEND_BYTES, file);
    end = ftell(file);
    if (status != 0 || first != g_written[0] || written != __APPEND_BYTES ||
        end != __APPEND_START + 2 * __APPEND_BYTES) {
        ERROR("clientreader: FAIL seek in %s: status %i, byte %i, wrote %u, position %i, errno %i", __APPEND_PATH,
              status, first, (unsigned int)written, (int)end, errno);
        (void)fclose(file);
        return -1;
    }
    if (fclose(file) != 0 || count != __APPEND_BYTES || position != __APPEND_START + __APPEND_BYTES) {
        ERROR("clientreader: FAIL appending to %s: %u bytes, position %i, errno %i", __APPEND_PATH,
              (unsigned int)count, (int)position, errno);
        return -1;
    }

    // The bytes of both writes are behind the first ones.
    file = __OpenWritten(__APPEND_PATH, "rb");
    if (file == NULL) {
        ERROR("clientreader: FAIL opening %s: errno %i", __APPEND_PATH, errno);
        return -1;
    }
    count = fread(data, 1, sizeof(data), file);
    if (fclose(file) != 0 || count != __APPEND_START + 2 * __APPEND_BYTES ||
        memcmp(data, g_written, __APPEND_START) != 0 ||
        memcmp(&data[__APPEND_START], g_written, 2 * __APPEND_BYTES) != 0) {
        ERROR("clientreader: FAIL reading %s back: %u bytes, errno %i", __APPEND_PATH, (unsigned int)count, errno);
        return -1;
    }
    return 0;
}

// Writes more bytes to a memory stream than it has room for. They stay in the stream
// buffer, so fclose is the call that fails. The byte behind the memory must not change.
static int
__CheckLostData(void)
{
    char   memory[9];
    FILE*  file = fmemopen(memory, 8, "wb");
    size_t count;
    int    status;

    memory[8] = '#';
    if (file == NULL) {
        ERROR("clientreader: FAIL opening a memory stream: errno %i", errno);
        return -1;
    }
    count = fwrite(g_written, 1, 32, file);
    status = fclose(file);
    if (count != 32 || status != EOF) {
        ERROR("clientreader: FAIL closing a full memory stream: %u bytes, status %i", (unsigned int)count, status);
        return -1;
    }
    if (memcmp(memory, g_written, 8) != 0 || memory[8] != '#') {
        ERROR("clientreader: FAIL the memory stream wrote other bytes, the one behind it is %i", memory[8]);
        return -1;
    }
    return 0;
}

// Lets the kernel write a result that starts in one mapping and ends in the next. The
// border lies between StartAddress and AllocationSize.
static int
__CheckKernelWrite(
    _In_ uintptr_t border,
    _In_ size_t    pageSize)
{
    OSMemoryDescriptor_t* descriptor;
    void*                 first = (void*)(border - pageSize);
    oserr_t               oserr;

    descriptor = (OSMemoryDescriptor_t*)(border - offsetof(OSMemoryDescriptor_t, AllocationSize));
    memset(descriptor, 0xFF, sizeof(OSMemoryDescriptor_t));
    oserr = MemoryQueryAllocation(first, descriptor);
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL the kernel did not write across two mappings: %u", oserr);
        return -1;
    }
    if (descriptor->StartAddress != (uintptr_t)first || descriptor->AllocationSize != pageSize) {
        ERROR("clientreader: FAIL the kernel wrote start 0x%llx and size %llu across two mappings",
              (unsigned long long)descriptor->StartAddress, (unsigned long long)descriptor->AllocationSize);
        return -1;
    }
    return 0;
}

// Lets the kernel read a request that starts in one mapping and ends in the next. The
// border lies between Access and Size, and the size of the new buffer shows what was read.
static int
__CheckKernelRead(
    _In_ uintptr_t border)
{
    SHM_t*     request = (SHM_t*)(border - offsetof(SHM_t, Size));
    OSHandle_t handle;
    oserr_t    oserr;
    size_t     length;

    memset(request, 0, sizeof(SHM_t));
    request->Flags = SHM_COMMIT;
    request->Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE;
    request->Size = __SHARED_BYTES;
    oserr = SHMCreate(request, &handle);
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL the kernel did not read across two mappings: %u", oserr);
        return -1;
    }

    length = SHMBufferLength(&handle);
    oserr = SHMRelease(&handle);
    if (oserr != OS_EOK) {
        ERROR("clientreader: FAIL releasing the shared buffer: %u", oserr);
        return -1;
    }
    if (length != __SHARED_BYTES) {
        ERROR("clientreader: FAIL the kernel read the size %u across two mappings", (unsigned int)length);
        return -1;
    }
    return 0;
}

// Makes mappings until two lie next to each other, and lets the kernel write and read a
// structure across their border. malloc joins such mappings, so any program can pass a
// buffer like this.
static int
__CheckTwoMappings(void)
{
    size_t    pageSize = MemoryPageSize();
    void*     mappings[__MAPPING_LIMIT];
    uintptr_t border = 0;
    int       count;
    int       status = -1;
    oserr_t   oserr;

    for (count = 0; count < __MAPPING_LIMIT && border == 0; count++) {
        oserr = MemoryAllocate(NULL, pageSize, MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE, &mappings[count]);
        if (oserr != OS_EOK) {
            ERROR("clientreader: FAIL allocating mapping %i: %u", count, oserr);
            goto exit;
        }

        for (int i = 0; i < count && border == 0; i++) {
            if ((uintptr_t)mappings[i] + pageSize == (uintptr_t)mappings[count]) {
                border = (uintptr_t)mappings[count];
            } else if ((uintptr_t)mappings[count] + pageSize == (uintptr_t)mappings[i]) {
                border = (uintptr_t)mappings[i];
            }
        }
    }

    if (border == 0) {
        ERROR("clientreader: FAIL found no two neighbouring mappings in %i", count);
        goto exit;
    }

    if (__CheckKernelWrite(border, pageSize) == 0 && __CheckKernelRead(border) == 0) {
        status = 0;
    }

exit:
    // Each mapping is freed on its own. The kernel refuses a range over two of them.
    for (int i = 0; i < count; i++) {
        oserr = MemoryFree(mappings[i], pageSize);
        if (oserr != OS_EOK) {
            ERROR("clientreader: FAIL freeing mapping %i: %u", i, oserr);
            status = -1;
        }
    }
    if (status == 0) {
        NOTICE("clientreader: the kernel wrote and read across two mappings, border 0x%llx, %i made",
               (unsigned long long)border, count);
    }
    return status;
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

    if (__CheckPushBack() != 0 || __CheckWrite() != 0 || __CheckUpdate() != 0 || __CheckSeek() != 0) {
        return 1;
    }
    if (__CheckSeekAfterPushBack() != 0 || __CheckAppend() != 0 || __CheckLostData() != 0) {
        return 1;
    }
    NOTICE("clientreader: seek after ungetc, append with seek and full memory passed");
    if (__CheckTwoMappings() != 0) {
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
