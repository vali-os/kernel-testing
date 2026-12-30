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
 * NVMe read and write test. A test program, never part of the normal
 * system: it is built by testing/nvme_boot.py and only goes into its test
 * images. On each disk it reads the files that are there, writes new files
 * and changes part of an existing one, flushes each written file, and reads
 * the written files back. It logs the SHA-256 of everything it reads, so the
 * runner can compare them with what it expects. The runner also reads the
 * disks on the host after the run.
 *
 * It runs as a system service: processd starts every service in the initial
 * ramdisk and hands it no command line. The arguments are built into the
 * program as one text line, NVMEIO_ARGUMENTS, which the image builder sets:
 * the number of seconds to wait for each disk, then one or more
 * directories, separated by spaces. For example:
 *
 *   60 /storage/vali-nvme-0001-n1/nvme-512 /storage/vali-nvme-0001-n2/nvme-4096
 *
 * What it does in each directory, in order:
 * 1. Read manifest.txt, which lists the files the runner put on the disk,
 *    one path per line, relative to the directory. The program tries to
 *    read it until it works or the wait is over, as filed mounts the disks
 *    some time after the services start. Then read every file it names.
 * 2. Write the files of g_newFiles, each with its own byte pattern
 *    (__PatternByte), in requests of 128 KiB. Each file is flushed with
 *    OSFlushFile before it is closed.
 * 3. Overwrite __OVERWRITE_LENGTH bytes of __OVERWRITE_FILE at byte
 *    __OVERWRITE_OFFSET with the pattern of seed __OVERWRITE_SEED, then
 *    flush and close it.
 * 4. Read back every file of steps 2 and 3.
 *
 * Result lines, all starting with "nvmeio: ":
 *   file <path> <bytes> bytes sha256 <hex>       (step 1)
 *   wrote <path> <bytes> bytes                    (step 2)
 *   overwrote <path> <bytes> bytes at <offset>    (step 3)
 *   readback <path> <bytes> bytes sha256 <hex>    (step 4)
 *   FAIL <what failed>: <error code>
 *   result PASS, <n> files | result FAIL, <n> files, <e> errors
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
#include <time.h>

#ifndef NVMEIO_ARGUMENTS
#define NVMEIO_ARGUMENTS ""
#endif

#define __REQUEST_BYTES   (128U * 1024U)
#define __MANIFEST_BYTES  4096U
#define __MAX_DIRECTORIES 4U
#define __PATH_LENGTH     256U
#define __WAIT_STEP_MS    500U

// The files step 2 writes: less than a sector, one page, more than one
// piece of 512 KiB, and an odd size. testing/nvme_boot.py has the same
// table.
static const struct {
    const char* Name;
    size_t      Size;
    unsigned    Seed;
} g_newFiles[] = {
    { "io-small.bin", 300, 1 },
    { "io-page.bin", 4096, 2 },
    { "io-large.bin", 1200U * 1024U, 3 },
    { "io-odd.bin", 77777, 4 }
};

// Step 3 changes these bytes of a file the runner put on the disk.
#define __OVERWRITE_FILE   "docs/pattern-64k.bin"
#define __OVERWRITE_OFFSET 10000U
#define __OVERWRITE_LENGTH 5000U
#define __OVERWRITE_SEED   9U

/////////////////////////////////////////////////////////////////////////////
// SHA-256 (FIPS 180-4).

typedef struct Sha256 {
    uint32_t State[8];
    uint64_t Length;
    uint8_t  Block[64];
    size_t   Used;
} Sha256_t;

static const uint32_t g_roundConstants[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define __ROTATE(value, bits) (((value) >> (bits)) | ((value) << (32U - (bits))))

static void
__Sha256Block(
    _InOut_ Sha256_t*      hash,
    _In_    const uint8_t* block)
{
    uint32_t words[64];
    uint32_t a, b, c, d, e, f, g, h;
    int      i;

    for (i = 0; i < 16; i++) {
        words[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
            ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = __ROTATE(words[i - 15], 7) ^ __ROTATE(words[i - 15], 18) ^ (words[i - 15] >> 3);
        uint32_t s1 = __ROTATE(words[i - 2], 17) ^ __ROTATE(words[i - 2], 19) ^ (words[i - 2] >> 10);
        words[i] = words[i - 16] + s0 + words[i - 7] + s1;
    }

    a = hash->State[0]; b = hash->State[1]; c = hash->State[2]; d = hash->State[3];
    e = hash->State[4]; f = hash->State[5]; g = hash->State[6]; h = hash->State[7];
    for (i = 0; i < 64; i++) {
        uint32_t sum1 = __ROTATE(e, 6) ^ __ROTATE(e, 11) ^ __ROTATE(e, 25);
        uint32_t choice = (e & f) ^ (~e & g);
        uint32_t first = h + sum1 + choice + g_roundConstants[i] + words[i];
        uint32_t sum0 = __ROTATE(a, 2) ^ __ROTATE(a, 13) ^ __ROTATE(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t second = sum0 + majority;

        h = g; g = f; f = e; e = d + first;
        d = c; c = b; b = a; a = first + second;
    }
    hash->State[0] += a; hash->State[1] += b; hash->State[2] += c; hash->State[3] += d;
    hash->State[4] += e; hash->State[5] += f; hash->State[6] += g; hash->State[7] += h;
}

static void
__Sha256Start(
    _Out_ Sha256_t* hash)
{
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };

    memcpy(hash->State, initial, sizeof(initial));
    hash->Length = 0;
    hash->Used = 0;
}

static void
__Sha256Add(
    _InOut_ Sha256_t*   hash,
    _In_    const void* data,
    _In_    size_t      length)
{
    const uint8_t* bytes = data;

    hash->Length += length;
    while (length > 0) {
        size_t part = sizeof(hash->Block) - hash->Used;
        if (part > length) {
            part = length;
        }
        memcpy(&hash->Block[hash->Used], bytes, part);
        hash->Used += part;
        bytes += part;
        length -= part;
        if (hash->Used == sizeof(hash->Block)) {
            __Sha256Block(hash, hash->Block);
            hash->Used = 0;
        }
    }
}

// Pads the last block, and writes the digest as 64 hex digits and a 0.
static void
__Sha256Finish(
    _InOut_ Sha256_t* hash,
    _Out_   char*     hexOut)
{
    uint64_t bits = hash->Length * 8U;
    uint8_t  padding = 0x80;
    uint8_t  zero = 0;
    uint8_t  length[8];
    int      i;

    __Sha256Add(hash, &padding, 1);
    while (hash->Used != 56) {
        __Sha256Add(hash, &zero, 1);
    }
    for (i = 0; i < 8; i++) {
        length[i] = (uint8_t)(bits >> (56 - i * 8));
    }
    __Sha256Add(hash, length, sizeof(length));
    for (i = 0; i < 8; i++) {
        snprintf(&hexOut[i * 8], 9, "%08x", hash->State[i]);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The test.

typedef struct IoTest {
    unsigned   WaitSeconds;
    char*      Directories[__MAX_DIRECTORIES];
    unsigned   DirectoryCount;
    OSHandle_t Buffer;
    unsigned   Files;
    unsigned   Errors;
} IoTest_t;

// Byte index of the pattern with the given seed. testing/nvme_boot.py
// computes the same bytes.
static uint8_t
__PatternByte(
    _In_ uint64_t index,
    _In_ unsigned seed)
{
    return (uint8_t)((index * 167U) + ((index >> 11) * 13U) + (seed * 29U));
}

static void
__Sleep(
    _In_ unsigned milliseconds)
{
    struct timespec until;

    // usched_job_sleep takes a time on the monotonic clock.
    if (timespec_get(&until, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("nvmeio: FAIL reading the clock for a sleep");
        return;
    }
    until.tv_sec += milliseconds / 1000U;
    until.tv_nsec += (long)(milliseconds % 1000U) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    if (usched_job_sleep(&until) != 0) {
        ERROR("nvmeio: FAIL sleeping %u ms", milliseconds);
    }
}

// Splits the argument line, which it changes, into the wait and the
// directories. Returns 0 when the line is valid.
static int
__ParseArguments(
    _In_  char*     line,
    _Out_ IoTest_t* test)
{
    char* word;
    char* end;

    word = strtok(line, " ");
    if (word == NULL) {
        return -1;
    }
    test->WaitSeconds = (unsigned)strtoul(word, &end, 10);
    if (*end != '\0') {
        return -1;
    }
    while ((word = strtok(NULL, " ")) != NULL) {
        if (test->DirectoryCount == __MAX_DIRECTORIES) {
            return -1;
        }
        test->Directories[test->DirectoryCount++] = word;
    }
    return test->DirectoryCount == 0 ? -1 : 0;
}

// Closes a file and logs a failure. Returns the first of status and the
// close result that is an error.
static oserr_t
__CloseFile(
    _In_    const char* path,
    _InOut_ OSHandle_t* file,
    _In_    oserr_t     status)
{
    oserr_t oserr;

    oserr = OSHandleRelease(file);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL closing %s: %u", path, oserr);
        if (status == OS_EOK) {
            status = oserr;
        }
    }
    return status;
}

// Reads a whole file into the hash, in requests of __REQUEST_BYTES. When
// copy is given, the bytes are also copied there, and copyLength must hold
// the whole file. Returns the byte count in sizeOut.
static oserr_t
__ReadFile(
    _In_  IoTest_t*   test,
    _In_  const char* path,
    _In_  Sha256_t*   hash,
    _In_  char*       copy,
    _In_  size_t      copyLength,
    _Out_ uint64_t*   sizeOut)
{
    OSHandle_t file;
    uint64_t   total = 0;
    size_t     transferred;
    oserr_t    oserr;

    *sizeOut = 0;
    oserr = OSOpenPath(path, __FILE_BINARY | __FILE_READ_ACCESS, FILE_PERMISSION_READ, &file);
    if (oserr != OS_EOK) {
        return oserr;
    }

    for (;;) {
        transferred = 0;
        oserr = OSTransferFile(file.ID, test->Buffer.ID, 0, false, __REQUEST_BYTES, &transferred);
        if (oserr != OS_EOK) {
            ERROR("nvmeio: FAIL reading %s at byte %llu: %u", path, total, oserr);
            break;
        }
        if (transferred == 0) {
            break;
        }
        __Sha256Add(hash, SHMBuffer(&test->Buffer), transferred);
        if (copy != NULL) {
            if (total + transferred >= copyLength) {
                ERROR("nvmeio: FAIL %s is larger than %u bytes", path, (unsigned)copyLength);
                oserr = OS_EOVERFLOW;
                break;
            }
            memcpy(copy + total, SHMBuffer(&test->Buffer), transferred);
        }
        total += transferred;
    }
    *sizeOut = total;
    return __CloseFile(path, &file, oserr);
}

// Reads one file and logs its hash with the given label.
static void
__CheckFile(
    _In_ IoTest_t*   test,
    _In_ const char* label,
    _In_ const char* path)
{
    Sha256_t hash;
    char     hex[65];
    uint64_t size = 0;
    oserr_t  oserr;

    __Sha256Start(&hash);
    oserr = __ReadFile(test, path, &hash, NULL, 0, &size);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL opening or reading %s: %u", path, oserr);
        test->Errors++;
        return;
    }
    __Sha256Finish(&hash, hex);
    NOTICE("nvmeio: %s %s %llu bytes sha256 %s", label, path, size, hex);
    test->Files++;
}

// Writes length bytes of the pattern with the given seed at the file's
// current position, which is at pattern index first, then flushes the
// file. The pattern index runs on with the file position.
static oserr_t
__WritePattern(
    _In_ IoTest_t*   test,
    _In_ const char* path,
    _In_ uuid_t      file,
    _In_ uint64_t    first,
    _In_ size_t      length,
    _In_ unsigned    seed)
{
    uint8_t* bytes = SHMBuffer(&test->Buffer);
    size_t   done = 0;
    size_t   transferred;
    oserr_t  oserr;

    while (done < length) {
        size_t part = length - done < __REQUEST_BYTES ? length - done : __REQUEST_BYTES;

        for (size_t i = 0; i < part; i++) {
            bytes[i] = __PatternByte(first + done + i, seed);
        }
        transferred = 0;
        oserr = OSTransferFile(file, test->Buffer.ID, 0, true, part, &transferred);
        if (oserr != OS_EOK) {
            ERROR("nvmeio: FAIL writing %s at byte %llu: %u", path, first + done, oserr);
            return oserr;
        }
        if (transferred != part) {
            ERROR("nvmeio: FAIL writing %s at byte %llu moved %u of %u bytes", path, first + done,
                  (unsigned)transferred, (unsigned)part);
            return OS_EINCOMPLETE;
        }
        done += part;
    }

    oserr = OSFlushFile(file);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL flushing %s: %u", path, oserr);
    }
    return oserr;
}

// Step 2: creates one new file with its pattern.
static void
__WriteNewFile(
    _In_ IoTest_t*   test,
    _In_ const char* path,
    _In_ size_t      size,
    _In_ unsigned    seed)
{
    OSHandle_t file;
    oserr_t    oserr;

    oserr = OSOpenPath(path, __FILE_CREATE | __FILE_TRUNCATE | __FILE_BINARY | __FILE_READ_ACCESS |
                       __FILE_WRITE_ACCESS, FILE_PERMISSION_READ | FILE_PERMISSION_WRITE, &file);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL creating %s: %u", path, oserr);
        test->Errors++;
        return;
    }
    oserr = __WritePattern(test, path, file.ID, 0, size, seed);
    oserr = __CloseFile(path, &file, oserr);
    if (oserr != OS_EOK) {
        test->Errors++;
        return;
    }
    NOTICE("nvmeio: wrote %s %u bytes", path, (unsigned)size);
}

// Step 3: changes part of a file that is on the disk already.
static void
__OverwriteFile(
    _In_ IoTest_t*   test,
    _In_ const char* path)
{
    UInteger64_t position = { .QuadPart = __OVERWRITE_OFFSET };
    OSHandle_t   file;
    oserr_t      oserr;

    oserr = OSOpenPath(path, __FILE_BINARY | __FILE_READ_ACCESS | __FILE_WRITE_ACCESS,
                       FILE_PERMISSION_READ | FILE_PERMISSION_WRITE, &file);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL opening %s for the overwrite: %u", path, oserr);
        test->Errors++;
        return;
    }
    oserr = OSSeekFile(file.ID, &position);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL seeking to byte %u of %s: %u", __OVERWRITE_OFFSET, path, oserr);
    } else {
        oserr = __WritePattern(test, path, file.ID, __OVERWRITE_OFFSET, __OVERWRITE_LENGTH, __OVERWRITE_SEED);
    }
    oserr = __CloseFile(path, &file, oserr);
    if (oserr != OS_EOK) {
        test->Errors++;
        return;
    }
    NOTICE("nvmeio: overwrote %s %u bytes at %u", path, __OVERWRITE_LENGTH, __OVERWRITE_OFFSET);
}

// Builds directory/name into path. Returns 0 when it fits.
static int
__JoinPath(
    _Out_ char*       path,
    _In_  const char* directory,
    _In_  const char* name)
{
    return snprintf(path, __PATH_LENGTH, "%s/%s", directory, name) >= (int)__PATH_LENGTH ? -1 : 0;
}

// Step 1: waits for the manifest of a directory, then reads every file it
// names. Returns 0 when the manifest could be read.
static int
__ReadManifestFiles(
    _In_ IoTest_t*   test,
    _In_ const char* directory)
{
    static char manifest[__MANIFEST_BYTES];
    char        path[__PATH_LENGTH];
    Sha256_t    hash;
    char        hex[65];
    uint64_t    size = 0;
    unsigned    waited = 0;
    char*       line;
    char*       next;
    oserr_t     oserr;

    if (__JoinPath(path, directory, "manifest.txt")) {
        ERROR("nvmeio: FAIL the path of %s is too long", directory);
        test->Errors++;
        return -1;
    }

    for (;;) {
        memset(manifest, 0, sizeof(manifest));
        __Sha256Start(&hash);
        oserr = __ReadFile(test, path, &hash, manifest, sizeof(manifest), &size);
        // Until filed has mounted the disk the path does not exist, so any
        // failure is tried again until the wait is over.
        if (oserr == OS_EOK || waited >= test->WaitSeconds * 1000U) {
            break;
        }
        __Sleep(__WAIT_STEP_MS);
        waited += __WAIT_STEP_MS;
    }
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL opening or reading %s after %u ms: %u", path, waited, oserr);
        test->Errors++;
        return -1;
    }
    __Sha256Finish(&hash, hex);
    NOTICE("nvmeio: file %s %llu bytes sha256 %s", path, size, hex);
    test->Files++;

    for (line = manifest; line != NULL && *line != '\0'; line = next) {
        next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        if (*line == '\0') {
            continue;
        }
        if (__JoinPath(path, directory, line)) {
            ERROR("nvmeio: FAIL the path of %s is too long", line);
            test->Errors++;
            continue;
        }
        __CheckFile(test, "file", path);
    }
    return 0;
}

static void
__CheckDirectory(
    _In_ IoTest_t*   test,
    _In_ const char* directory)
{
    char   path[__PATH_LENGTH];
    size_t i;

    if (__ReadManifestFiles(test, directory)) {
        return;
    }

    for (i = 0; i < sizeof(g_newFiles) / sizeof(g_newFiles[0]); i++) {
        if (__JoinPath(path, directory, g_newFiles[i].Name)) {
            test->Errors++;
            continue;
        }
        __WriteNewFile(test, path, g_newFiles[i].Size, g_newFiles[i].Seed);
    }
    if (__JoinPath(path, directory, __OVERWRITE_FILE)) {
        test->Errors++;
        return;
    }
    __OverwriteFile(test, path);

    for (i = 0; i < sizeof(g_newFiles) / sizeof(g_newFiles[0]); i++) {
        if (__JoinPath(path, directory, g_newFiles[i].Name) == 0) {
            __CheckFile(test, "readback", path);
        }
    }
    if (__JoinPath(path, directory, __OVERWRITE_FILE) == 0) {
        __CheckFile(test, "readback", path);
    }
}

static void
__IoMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    static char     arguments[] = NVMEIO_ARGUMENTS;
    static IoTest_t test;
    unsigned        i;
    oserr_t         oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("nvmeio: arguments \"%s\"", NVMEIO_ARGUMENTS);
    memset(&test, 0, sizeof(test));
    test.Buffer.ID = UUID_INVALID;
    if (__ParseArguments(arguments, &test)) {
        ERROR("nvmeio: FAIL the arguments are not \"<seconds> <directory>...\"");
        test.Errors++;
        goto result;
    }

    oserr = SHMCreate(
        &(SHM_t) {
            .Flags = SHM_COMMIT,
            .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
            .Size = __REQUEST_BYTES
        },
        &test.Buffer
    );
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL creating the transfer buffer: %u", oserr);
        test.Errors++;
        goto result;
    }

    for (i = 0; i < test.DirectoryCount; i++) {
        __CheckDirectory(&test, test.Directories[i]);
    }

    oserr = OSHandleRelease(&test.Buffer);
    if (oserr != OS_EOK) {
        ERROR("nvmeio: FAIL releasing the transfer buffer: %u", oserr);
        test.Errors++;
    }

result:
    if (test.Errors == 0) {
        NOTICE("nvmeio: result PASS, %u files", test.Files);
    } else {
        ERROR("nvmeio: result FAIL, %u files, %u errors", test.Files, test.Errors);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__IoMain, NULL) == UUID_INVALID) {
        ERROR("nvmeio: FAIL queueing the test job");
    }
}
