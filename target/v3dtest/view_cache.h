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
 * V3D board test, the view cache test ("v3d-view-cache"): it asks the kernel
 * whether the client views of a graphics buffer are cached or uncached.
 *
 * The driver creates its buffers through the DMA context of the GPU, and the
 * kernel takes the CPU cache policy from that context. A GPU that does not
 * see the CPU cache gets uncached storage, so every CPU mapping of it,
 * client views included, is uncached. A GPU that sees the cache gets cached
 * storage. On the Raspberry Pi 4 and 5 the GPU does not see the cache, so
 * there the views must be uncached.
 *
 * What the program can know: nothing about the DMA context. It reaches the
 * driver only through the graphics protocol, and that says nothing about
 * caches. So the test prints the policy it finds as a fact, and fails only on
 * what is wrong on every machine:
 * - the memory query fails,
 * - the program's own ordinary memory reads as uncached, so the query cannot
 *   be trusted,
 * - the pages of one view differ, or the views of two buffers differ. The
 *   driver creates all storage of its buffers through one DMA context, so
 *   all of it has one policy, and every mapping of it follows that policy.
 * A person reading the output of a Raspberry Pi run checks that the line
 * says uncached.
 *
 * The steps:
 * 1. The first steps of every test: the device, a session, the GPU.
 * 2. Create two buffers of V3D_VIEW_CACHE_BUFFER_BYTES. The driver gives a
 *    buffer one client view with one access, so each buffer gets its own.
 * 3. The view-cache step: query one page of the program's own memory, then
 *    open a read and write view of the first buffer and a read only view of
 *    the second, one after the other, and query every page of each. Nothing
 *    is written.
 */

#ifndef __V3D_VIEW_CACHE_H__
#define __V3D_VIEW_CACHE_H__

#include "test_run.h"

// The size of each buffer whose view the test queries: 16 pages of 4 KiB.
#define V3D_VIEW_CACHE_BUFFER_BYTES (64U * 1024U)
#define V3D_VIEW_CACHE_MAX_PAGES    16U

/** The CPU cache policy the kernel reports for a mapping. */
enum V3dViewCachePolicy {
    V3dViewCacheUnknown,
    V3dViewCacheCached,
    V3dViewCacheUncached,
    V3dViewCacheMixed
};

/** The two views the test opens, in that order, one for each buffer. */
enum V3dViewCacheView {
    V3dViewCacheReadWrite,
    V3dViewCacheReadOnly,
    V3dViewCacheViews
};

/**
 * @brief One run of the view cache test.
 * Run: The run: the transport, the session, what it holds and the result.
 * Buffers: The buffer of each view.
 * Ordinary: The policy of the program's own memory.
 * Views: The policy of each view, all of its pages together.
 * Pages: The pages each view has.
 * FirstOther: For a mixed view, the first page whose policy differs from
 *             the policy of page 0.
 */
struct V3dViewCache {
    struct V3dTestRun            Run;
    struct ctt_graphicsobjectref Buffers[V3dViewCacheViews];
    enum V3dViewCachePolicy      Ordinary;
    enum V3dViewCachePolicy      Views[V3dViewCacheViews];
    uint32_t                     Pages[V3dViewCacheViews];
    uint32_t                     FirstOther[V3dViewCacheViews];
};

/**
 * @brief The name of a policy in the output: "cached", "uncached", "mixed"
 * or "unknown".
 */
__EXTERN const char*
V3dViewCachePolicyName(
    _In_ enum V3dViewCachePolicy policy);

/**
 * @brief Runs every step after the driver was found, and then lets go of
 * what the steps created, also after a failure. view->Run.Result holds the
 * outcome afterwards, and view->Views the policy of each view.
 *
 * @param view The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for each job, in nanoseconds. The test sends
 *               no job, but the run keeps the value.
 */
__EXTERN void
V3dViewCacheRun(
    _Out_ struct V3dViewCache*           view,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

#endif //!__V3D_VIEW_CACHE_H__
