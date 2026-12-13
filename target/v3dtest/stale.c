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
 * V3D board test, the two stale data tests: the steps. See stale.h for what
 * each test does and why.
 *
 * The memory the tests fill and stream through is ordinary memory from
 * MemoryAllocate, not the heap of the C library. MemoryFree gives its pages
 * back to the kernel at once, and the heap would keep them.
 */

#include <ddk/utils.h>
#include <os/memory.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "stale.h"
#include "test_views.h"

// The prefix of every line of each test.
#define V3D_STALE_HANDOVER_PREFIX  "v3d-stale-handover"
#define V3D_STALE_GPU_WRITE_PREFIX "v3d-stale-gpu-write"

// What the program asks MemoryAllocate for: pages that exist at once, which
// it reads and writes.
#define V3D_STALE_MEMORY_FLAGS (MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE)

// Words of 8 bytes in one cache line.
#define V3D_STALE_LINE_WORDS (V3D_STALE_LINE_BYTES / sizeof(uint64_t))

// Nanoseconds in a microsecond, for the times in the output.
#define V3D_STALE_NS_PER_US 1000U

/////////////////////////////////////////////////////////////////////////////
// The scan.

/** Adds one wrong byte to the scan, and keeps its place if it is among the first. */
static void
__NoteWrongByte(
    _InOut_ struct V3dStaleScan* scan,
    _In_    uint32_t             buffer,
    _In_    uint64_t             offset,
    _In_    uint8_t              value)
{
    if (scan->WrongBytes == 0) {
        scan->FirstValue = value;
    }
    if (scan->OffsetCount < V3D_STALE_MAX_OFFSETS) {
        scan->Buffers[scan->OffsetCount] = buffer;
        scan->Offsets[scan->OffsetCount] = offset;
        scan->OffsetCount++;
    }
    scan->WrongBytes++;
}

void
V3dStaleScanBytes(
    _InOut_ struct V3dStaleScan* scan,
    _In_    uint32_t             buffer,
    _In_    const uint8_t*       bytes,
    _In_    size_t               length,
    _In_    uint32_t             expected)
{
    const uint64_t* words = (const uint64_t*)bytes;
    uint8_t         expectedBytes[sizeof(uint64_t)];
    uint64_t        pattern;
    uint64_t        line[V3D_STALE_LINE_WORDS];
    uint8_t         lineBytes[V3D_STALE_LINE_BYTES];
    uint32_t        wrong;
    size_t          lines = length / V3D_STALE_LINE_BYTES;
    size_t          i;
    size_t          j;
    bool            same;

    // The word of 8 bytes the memory must hold, built byte by byte, so the
    // byte order of the CPU does not matter.
    for (i = 0; i < sizeof(expectedBytes); i++) {
        expectedBytes[i] = (uint8_t)(expected >> (8U * (i % 4U)));
    }
    memcpy(&pattern, expectedBytes, sizeof(pattern));

    for (i = 0; i < lines; i++) {
        // One load of 8 bytes at a time: each read of uncached memory is a
        // transfer of its own on the bus.
        same = true;
        for (j = 0; j < V3D_STALE_LINE_WORDS; j++) {
            line[j] = words[i * V3D_STALE_LINE_WORDS + j];
            same = same && line[j] == pattern;
        }
        scan->Bytes += V3D_STALE_LINE_BYTES;
        if (same) {
            continue;
        }

        memcpy(lineBytes, line, sizeof(lineBytes));
        wrong = 0;
        for (j = 0; j < V3D_STALE_LINE_BYTES; j++) {
            if (lineBytes[j] != expectedBytes[j % sizeof(expectedBytes)]) {
                __NoteWrongByte(scan, buffer, (uint64_t)(i * V3D_STALE_LINE_BYTES + j), lineBytes[j]);
                wrong++;
            }
        }
        scan->WrongLines++;
        if (wrong == V3D_STALE_LINE_BYTES) {
            scan->WholeLines++;
        }
    }
}

/**
 * The context of one scan of a view.
 * Scan: Where the findings go.
 * Buffer: The number of the buffer, for the offsets.
 * Length: Bytes to scan from the first byte of the view.
 * Expected: The value every four bytes must hold.
 */
struct __ScanContext {
    struct V3dStaleScan* Scan;
    uint32_t             Buffer;
    size_t               Length;
    uint32_t             Expected;
};

/** Scans the bytes of a view. Runs inside CPU read access. */
static oserr_t
__ScanView(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    struct __ScanContext* scan = context;
    (void)length;

    V3dStaleScanBytes(scan->Scan, scan->Buffer, bytes, scan->Length, scan->Expected);
    return OS_EOK;
}

/**
 * @brief The compare step: logs what the scan found and fails the test when
 * a byte was wrong.
 *
 * @param run The run.
 * @param scan The scan of every buffer.
 * @param expected What every byte should hold, in words, for the output.
 * @return OS_EOK when every byte held what it should, OS_EUNKNOWN otherwise.
 */
static oserr_t
__CompareStep(
    _InOut_ struct V3dTestRun*         run,
    _In_    const struct V3dStaleScan* scan,
    _In_    const char*                expected)
{
    uint32_t i;

    if (scan->WrongBytes == 0) {
        NOTICE("%s: compare: ok, all %llu bytes hold %s", run->Result.Prefix, (unsigned long long)scan->Bytes,
               expected);
        return OS_EOK;
    }

    for (i = 0; i < scan->OffsetCount; i++) {
        ERROR("%s: compare: wrong byte %u of %u at offset 0x%llx of buffer %u", run->Result.Prefix, i + 1U,
              scan->OffsetCount, (unsigned long long)scan->Offsets[i], scan->Buffers[i]);
    }
    if (scan->WholeLines == scan->WrongLines) {
        ERROR("%s: compare: every wrong byte lies in a line of 64 bytes that is wrong in all its bytes, "
              "as a cache line writes it", run->Result.Prefix);
    } else {
        ERROR("%s: compare: %llu lines of 64 bytes are only partly wrong, which a cache line does not write",
              run->Result.Prefix, (unsigned long long)(scan->WrongLines - scan->WholeLines));
    }
    V3dTestFail(&run->Result, V3dTestStepCompare, OS_EOK,
                "%llu of %llu bytes do not hold %s. Lines of 64 bytes with a wrong byte: %llu, wrong in all 64: "
                "%llu, first wrong byte 0x%02x", (unsigned long long)scan->WrongBytes,
                (unsigned long long)scan->Bytes, expected, (unsigned long long)scan->WrongLines,
                (unsigned long long)scan->WholeLines, scan->FirstValue);
    return OS_EUNKNOWN;
}

/////////////////////////////////////////////////////////////////////////////
// The memory the CPU cache is made to evict.

/**
 * @brief Sets aside the memory of the evict step. A failure is recorded at
 * the given step.
 */
static oserr_t
__SetAsideEviction(
    _InOut_ struct V3dTestRun*       run,
    _In_    enum V3dTestStep         step,
    _Out_   struct V3dStaleEviction* eviction)
{
    void*   memory;
    oserr_t status;

    status = MemoryAllocate(NULL, V3D_STALE_EVICT_BYTES, V3D_STALE_MEMORY_FLAGS, &memory);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "setting aside %u bytes of memory to stream through failed: %u",
                    V3D_STALE_EVICT_BYTES, status);
        return status;
    }
    eviction->Bytes = memory;
    eviction->Length = V3D_STALE_EVICT_BYTES;
    return OS_EOK;
}

/**
 * @brief Gives the memory of the evict step back, if any is set aside. A
 * failure only gives a warning: the result of the test is decided by then.
 */
static void
__FreeEviction(
    _In_    const struct V3dTestRun* run,
    _InOut_ struct V3dStaleEviction* eviction)
{
    oserr_t status;

    if (eviction->Bytes == NULL) {
        return;
    }
    status = MemoryFree(eviction->Bytes, eviction->Length);
    if (status != OS_EOK) {
        WARNING("%s: giving back the memory of the evict step failed: %u", run->Result.Prefix, status);
    }
    eviction->Bytes = NULL;
    eviction->Length = 0;
}

/**
 * @brief The evict step: reads and writes one byte of every cache line of
 * the memory, V3D_STALE_EVICT_PASSES times. Each access brings a line into
 * the cache, so the cache has to evict the lines it held before. Sets the
 * memory aside first when the test has not done so.
 */
static oserr_t
__EvictStep(
    _InOut_ struct V3dTestRun*       run,
    _InOut_ struct V3dStaleEviction* eviction)
{
    volatile uint8_t* bytes;
    uint64_t          start;
    uint64_t          spent;
    size_t            offset;
    uint32_t          pass;
    oserr_t           status;

    if (eviction->Bytes == NULL) {
        status = __SetAsideEviction(run, V3dTestStepEvict, eviction);
        if (status != OS_EOK) {
            return status;
        }
    }

    // volatile keeps every access, so the compiler cannot drop the loop.
    bytes = eviction->Bytes;
    start = run->Transport->Now(run->Transport->Context);
    for (pass = 0; pass < V3D_STALE_EVICT_PASSES; pass++) {
        for (offset = 0; offset < eviction->Length; offset += V3D_STALE_LINE_BYTES) {
            bytes[offset] = (uint8_t)(bytes[offset] + 1U);
        }
    }
    spent = run->Transport->Now(run->Transport->Context) - start;
    NOTICE("%s: evict: ok, read and wrote every line of %zu bytes of ordinary memory %u times in %llu us",
           run->Result.Prefix, eviction->Length, V3D_STALE_EVICT_PASSES,
           (unsigned long long)(spent / V3D_STALE_NS_PER_US));
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The handover test.

/**
 * @brief The fill step: sets aside the memory of the evict step, then fills
 * ordinary memory with the fill byte and gives it back at once. It logs
 * nothing on success, because a log line between the fill and the buffers
 * could take some of the pages it gave back. The create-buffers step logs
 * the fill after the buffers exist.
 */
static oserr_t
__FillStep(
    _InOut_ struct V3dStaleHandover* handover)
{
    struct V3dTestRun* run = &handover->Run;
    void*              memory;
    oserr_t            status;

    status = __SetAsideEviction(run, V3dTestStepFill, &handover->Eviction);
    if (status != OS_EOK) {
        return status;
    }
    status = MemoryAllocate(NULL, V3D_STALE_FILL_BYTES, V3D_STALE_MEMORY_FLAGS, &memory);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepFill, status, "setting aside %u bytes of memory to fill failed: %u",
                    V3D_STALE_FILL_BYTES, status);
        return status;
    }
    // The last part of this memset stays in the cache as dirty lines.
    memset(memory, V3D_STALE_FILL_BYTE, V3D_STALE_FILL_BYTES);
    status = MemoryFree(memory, V3D_STALE_FILL_BYTES);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepFill, status, "giving back the filled memory failed: %u", status);
        return status;
    }
    return OS_EOK;
}

/** @brief The create-buffers step: the buffers, right after the fill. */
static oserr_t
__CreateBuffersStep(
    _InOut_ struct V3dStaleHandover* handover)
{
    struct V3dTestRun* run = &handover->Run;
    uint32_t           i;
    oserr_t            status;

    for (i = 0; i < V3D_STALE_BUFFERS; i++) {
        status = V3dTestCreateBuffer(run, V3D_STALE_BUFFER_BYTES, "stale", &handover->Buffers[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    NOTICE("%s: fill: ok, wrote %u bytes of 0x%02x into ordinary memory and gave it back, %u bytes are set "
           "aside for the evict step", run->Result.Prefix, V3D_STALE_FILL_BYTES, V3D_STALE_FILL_BYTE,
           V3D_STALE_EVICT_BYTES);
    NOTICE("%s: create-buffers: ok, %u buffers of %u bytes right after the fill, nothing written to them",
           run->Result.Prefix, V3D_STALE_BUFFERS, V3D_STALE_BUFFER_BYTES);
    return OS_EOK;
}

/** @brief The read-back step: scans every buffer through a read only view. */
static oserr_t
__ReadBuffersStep(
    _InOut_ struct V3dStaleHandover* handover)
{
    struct __ScanContext context = {
        .Scan = &handover->Scan,
        .Length = V3D_STALE_BUFFER_BYTES,
        .Expected = 0
    };
    uint32_t             i;
    oserr_t              status;

    for (i = 0; i < V3D_STALE_BUFFERS; i++) {
        context.Buffer = i;
        status = V3dTestReadBuffer(&handover->Run, &handover->Buffers[i], "stale buffer", V3D_STALE_BUFFER_BYTES,
                                   __ScanView, &context);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

void
V3dStaleHandoverRun(
    _Out_ struct V3dStaleHandover*       handover,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    struct V3dTestRun* run = &handover->Run;

    memset(handover, 0, sizeof(*handover));
    V3dTestRunInit(run, V3D_STALE_HANDOVER_PREFIX, transport, waitNs);

    // Each step records its own failure.
    if (V3dTestOpen(run) == OS_EOK &&
        __FillStep(handover) == OS_EOK &&
        __CreateBuffersStep(handover) == OS_EOK &&
        __EvictStep(run, &handover->Eviction) == OS_EOK &&
        __ReadBuffersStep(handover) == OS_EOK &&
        __CompareStep(run, &handover->Scan, "zero") == OS_EOK) {
        run->Result.Verdict = V3dTestPassed;
    }
    __FreeEviction(run, &handover->Eviction);
    V3dTestReleaseAll(run);
}

/////////////////////////////////////////////////////////////////////////////
// The GPU write test.

/** @brief The steps of the clear test up to the end of the clear job. */
static oserr_t
__ClearSteps(
    _InOut_ struct V3dClear* clear)
{
    struct V3dClearJob job;
    oserr_t            status;

    status = V3dClearSetUp(clear, V3D_CLEAR_LIST_BYTES);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dClearPrepareLists(clear);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dClearWriteList(clear, clear->Lists.Bytes, V3D_CLEAR_LIST_BYTES);
    if (status != OS_EOK) {
        return status;
    }
    V3dClearBuildJob(clear, &job);
    status = V3dClearSubmit(clear, &job);
    if (status != OS_EOK) {
        return status;
    }
    return V3dTestWait(&clear->Run);
}

/** @brief The read-back step: scans the target through a read only view. */
static oserr_t
__ReadTargetStep(
    _InOut_ struct V3dStaleGpuWrite* gpuWrite)
{
    struct __ScanContext context = {
        .Scan = &gpuWrite->Scan,
        .Buffer = 0,
        .Length = V3D_CLEAR_TARGET_BYTES,
        .Expected = V3D_CLEAR_COLOR
    };

    return V3dTestReadBuffer(&gpuWrite->Clear.Run, &gpuWrite->Clear.Target, "target", V3D_CLEAR_TARGET_BYTES,
                             __ScanView, &context);
}

void
V3dStaleGpuWriteRun(
    _Out_ struct V3dStaleGpuWrite*       gpuWrite,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    struct V3dTestRun* run = &gpuWrite->Clear.Run;
    char               expected[32];

    memset(gpuWrite, 0, sizeof(*gpuWrite));
    V3dTestRunInit(run, V3D_STALE_GPU_WRITE_PREFIX, transport, waitNs);

    // Each step records its own failure.
    snprintf(expected, sizeof(expected), "the clear colour 0x%08x", V3D_CLEAR_COLOR);
    if (__ClearSteps(&gpuWrite->Clear) == OS_EOK &&
        __EvictStep(run, &gpuWrite->Eviction) == OS_EOK &&
        __ReadTargetStep(gpuWrite) == OS_EOK &&
        __CompareStep(run, &gpuWrite->Scan, expected) == OS_EOK) {
        run->Result.Verdict = V3dTestPassed;
    }
    __FreeEviction(run, &gpuWrite->Eviction);
    V3dTestReleaseAll(run);
}
