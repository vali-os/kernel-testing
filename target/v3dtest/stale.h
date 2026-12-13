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
 * V3D board test, the two stale data tests. They look for old bytes that a
 * CPU cache line writes over a graphics buffer after the buffer was made or
 * after the GPU wrote it. On a board where the GPU does not see the CPU
 * cache, the driver's buffers are uncached, and the kernel must clean and
 * invalidate their pages when it hands them over (docs/dma-design.md, the
 * passage about uncached storage). A dirty line that is left behind for such
 * a page is written back to memory when the cache evicts it, and it then
 * replaces 64 bytes of the buffer.
 *
 * The handover test ("v3d-stale-handover"):
 * 1. The first steps of every test: the device, a session, the GPU.
 * 2. The fill step. It sets aside V3D_STALE_EVICT_BYTES of ordinary memory
 *    for step 4 first, so that memory does not take the pages of step 3.
 *    Then it fills V3D_STALE_FILL_BYTES of ordinary memory with
 *    V3D_STALE_FILL_BYTE and gives it back to the kernel at once. The last
 *    part it wrote is still in the CPU cache, as dirty lines.
 * 3. It creates V3D_STALE_BUFFERS buffers of V3D_STALE_BUFFER_BYTES right
 *    after that, as many bytes as it gave back. The kernel hands out the
 *    pages it got back last first, so the buffers are likely to get them.
 *    The program writes nothing to the buffers.
 * 4. The evict step: it reads and writes every cache line of the memory of
 *    step 2, V3D_STALE_EVICT_PASSES times. That memory is larger than the
 *    last level cache of both boards (1 MiB of L2 on the Pi 4, 2 MiB of L3
 *    on the Compute Module 5), so the cache must evict the lines it held,
 *    and a dirty line goes back to memory then.
 * 5. It reads every buffer through a read only client view. Every byte must
 *    be zero.
 * Without the handover in the kernel, the buffers hold 64 byte lines of
 * V3D_STALE_FILL_BYTE. Whether that shows in one run depends on which pages
 * the kernel hands out and on what the cache evicts, so the test can see the
 * fault, but it cannot rule it out.
 *
 * The GPU write test ("v3d-stale-gpu-write"):
 * 1. The steps of the clear test (clear.h) up to the end of the clear job:
 *    the GPU writes the clear colour into every pixel of the 16 KiB target.
 * 2. The evict step, as above.
 * 3. It reads the target through a read only client view. Every pixel must
 *    hold the clear colour. A dirty line of zeros that the kernel left when
 *    it made the target would show here as 64 zero bytes.
 *
 * Both tests report how many bytes differ, in how many lines of 64 bytes,
 * how many of those lines differ in every byte, and where the first ones
 * are. Lines that differ in every byte are what a cache line writes.
 */

#ifndef __V3D_STALE_H__
#define __V3D_STALE_H__

#include "clear.h"

// Bytes of one cache line on the Cortex-A72 and Cortex-A76.
#define V3D_STALE_LINE_BYTES 64U

// The handover test: the ordinary memory it fills and gives back, the byte
// it fills it with, and the buffers it creates right after. The buffers hold
// as many bytes as the memory it gave back, and stay far below the limits of
// the driver (docs/graphics-job-buffer-limit.md): 1024 buffers of up to
// 256 MiB, 1 GiB in a session.
#define V3D_STALE_FILL_BYTES   (8U * 1024U * 1024U)
#define V3D_STALE_FILL_BYTE    0xA5U
#define V3D_STALE_BUFFERS      8U
#define V3D_STALE_BUFFER_BYTES (V3D_STALE_FILL_BYTES / V3D_STALE_BUFFERS)

// The ordinary memory the evict step streams through, and how often. 8 MiB
// is four times the largest last level cache of the two boards.
#define V3D_STALE_EVICT_BYTES  (8U * 1024U * 1024U)
#define V3D_STALE_EVICT_PASSES 2U

// The first wrong bytes the output names.
#define V3D_STALE_MAX_OFFSETS 4U

/**
 * @brief What a scan of one or more buffers found.
 * Bytes: Bytes scanned.
 * WrongBytes: Bytes that do not hold the expected value.
 * WrongLines: Lines of 64 bytes with at least one wrong byte.
 * WholeLines: Lines of 64 bytes in which every byte is wrong.
 * OffsetCount, Buffers, Offsets: The first wrong bytes: the buffer, as the
 *          test numbers them, and the offset in it.
 * FirstValue: The value of the first wrong byte.
 */
struct V3dStaleScan {
    uint64_t Bytes;
    uint64_t WrongBytes;
    uint64_t WrongLines;
    uint64_t WholeLines;
    uint32_t OffsetCount;
    uint32_t Buffers[V3D_STALE_MAX_OFFSETS];
    uint64_t Offsets[V3D_STALE_MAX_OFFSETS];
    uint8_t  FirstValue;
};

/**
 * @brief Ordinary memory to stream through, so the CPU cache evicts what it
 * held. Bytes is NULL while none is set aside.
 */
struct V3dStaleEviction {
    uint8_t* Bytes;
    size_t   Length;
};

/**
 * @brief One run of the handover test.
 * Run: The run: the transport, the session, what it holds and the result.
 * Eviction: The memory of the evict step.
 * Buffers: The buffers, in the order of creation.
 * Scan: What the read back found.
 */
struct V3dStaleHandover {
    struct V3dTestRun            Run;
    struct V3dStaleEviction      Eviction;
    struct ctt_graphicsobjectref Buffers[V3D_STALE_BUFFERS];
    struct V3dStaleScan          Scan;
};

/**
 * @brief One run of the GPU write test.
 * Clear: The run of the clear steps: the run, the buffers, the mappings and
 *        the clear lists.
 * Eviction: The memory of the evict step.
 * Scan: What the read back of the target found.
 */
struct V3dStaleGpuWrite {
    struct V3dClear         Clear;
    struct V3dStaleEviction Eviction;
    struct V3dStaleScan     Scan;
};

/**
 * @brief Checks bytes against a value that repeats every four bytes and adds
 * what it finds to a scan. Reads the bytes eight at a time, because reads of
 * uncached memory are slow.
 *
 * @param scan The scan to add to.
 * @param buffer The number of the buffer, for the offsets in the output.
 * @param bytes The bytes. Must be aligned to 8 bytes.
 * @param length Number of bytes. Must be a multiple of V3D_STALE_LINE_BYTES.
 * @param expected The value every four bytes must hold, in the byte order
 *                 of memory: the first byte is the lowest 8 bits.
 */
__EXTERN void
V3dStaleScanBytes(
    _InOut_ struct V3dStaleScan* scan,
    _In_    uint32_t             buffer,
    _In_    const uint8_t*       bytes,
    _In_    size_t               length,
    _In_    uint32_t             expected);

/**
 * @brief Runs every step of the handover test after the driver was found,
 * and then lets go of what the steps created and of the memory they set
 * aside, also after a failure. handover->Run.Result holds the outcome
 * afterwards.
 *
 * @param handover The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for each job, in nanoseconds. The test
 *               sends no job, but the run keeps the value.
 */
__EXTERN void
V3dStaleHandoverRun(
    _Out_ struct V3dStaleHandover*       handover,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

/**
 * @brief Runs every step of the GPU write test after the driver was found,
 * and then lets go of what the steps created and of the memory they set
 * aside, also after a failure. gpuWrite->Clear.Run.Result holds the outcome
 * afterwards.
 *
 * @param gpuWrite The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for the clear job, in nanoseconds.
 */
__EXTERN void
V3dStaleGpuWriteRun(
    _Out_ struct V3dStaleGpuWrite*       gpuWrite,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

#endif //!__V3D_STALE_H__
