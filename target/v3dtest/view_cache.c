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
 * V3D board test, the view cache test: the steps. See view_cache.h for what
 * the test can know and what it checks.
 */

#include <ddk/utils.h>
#include <os/memory.h>
#include <string.h>

#include "test_views.h"
#include "view_cache.h"

// The prefix of every line of the test.
#define V3D_VIEW_CACHE_PREFIX "v3d-view-cache"

// The name of each view in the output.
static const char* g_viewNames[V3dViewCacheViews] = {
    [V3dViewCacheReadWrite] = "read and write",
    [V3dViewCacheReadOnly]  = "read only"
};

const char*
V3dViewCachePolicyName(
    _In_ enum V3dViewCachePolicy policy)
{
    switch (policy) {
        case V3dViewCacheCached:   return "cached";
        case V3dViewCacheUncached: return "uncached";
        case V3dViewCacheMixed:    return "mixed";
        case V3dViewCacheUnknown:  break;
    }
    return "unknown";
}

/** The policy of one page, from the attributes the kernel reports. */
static enum V3dViewCachePolicy
__PolicyOf(
    _In_ unsigned int attributes)
{
    return (attributes & MEMORY_UNCHACHEABLE) != 0 ? V3dViewCacheUncached : V3dViewCacheCached;
}

/**
 * @brief Asks the kernel for the attributes of every page of a range.
 *
 * @param bytes The first byte of the range.
 * @param length Length of the range in bytes.
 * @param pagesOut Receives the number of pages.
 * @param policyOut Receives the policy of all pages, or V3dViewCacheMixed
 *                  when they differ.
 * @param firstOtherOut Receives the first page whose policy differs from
 *                      page 0, or 0.
 * @return OS_EOK, OS_EBUFFER for a range of more than
 *         V3D_VIEW_CACHE_MAX_PAGES pages, or the error of the query.
 */
static oserr_t
__QueryPages(
    _In_  const void*              bytes,
    _In_  size_t                   length,
    _Out_ uint32_t*                pagesOut,
    _Out_ enum V3dViewCachePolicy* policyOut,
    _Out_ uint32_t*                firstOtherOut)
{
    unsigned int            attributes[V3D_VIEW_CACHE_MAX_PAGES];
    size_t                  pageSize = MemoryPageSize();
    size_t                  pages;
    enum V3dViewCachePolicy policy;
    uint32_t                i;
    oserr_t                 status;

    // The kernel writes one entry for each page of the length.
    pages = (length + pageSize - 1U) / pageSize;
    if (pages == 0 || pages > V3D_VIEW_CACHE_MAX_PAGES) {
        return OS_EBUFFER;
    }
    status = MemoryQueryAttributes((void*)bytes, length, attributes);
    if (status != OS_EOK) {
        return status;
    }

    policy = __PolicyOf(attributes[0]);
    *firstOtherOut = 0;
    for (i = 1; i < pages; i++) {
        if (__PolicyOf(attributes[i]) != policy) {
            *firstOtherOut = i;
            policy = V3dViewCacheMixed;
            break;
        }
    }
    *pagesOut = (uint32_t)pages;
    *policyOut = policy;
    return OS_EOK;
}

/**
 * The context of the query of one view.
 * Test: The run.
 * Which: The view.
 */
struct __ViewQuery {
    struct V3dViewCache*  Test;
    enum V3dViewCacheView Which;
};

/** Queries every page of a view and records its policy. Runs inside CPU access. */
static oserr_t
__QueryView(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    struct __ViewQuery*  query = context;
    struct V3dViewCache* view = query->Test;
    oserr_t              status;

    status = __QueryPages(bytes, length, &view->Pages[query->Which], &view->Views[query->Which],
                          &view->FirstOther[query->Which]);
    if (status != OS_EOK) {
        V3dTestFail(&view->Run.Result, V3dTestStepViewCache, status,
                    "querying the %zu bytes of the %s view failed: %u", length, g_viewNames[query->Which], status);
        return status;
    }
    if (view->Views[query->Which] == V3dViewCacheMixed) {
        NOTICE("%s: view-cache: the %s view has %u pages, page %u differs from page 0", view->Run.Result.Prefix,
               g_viewNames[query->Which], view->Pages[query->Which], view->FirstOther[query->Which]);
    } else {
        NOTICE("%s: view-cache: the %s view has %u pages, all %s", view->Run.Result.Prefix,
               g_viewNames[query->Which], view->Pages[query->Which],
               V3dViewCachePolicyName(view->Views[query->Which]));
    }
    return OS_EOK;
}

static oserr_t
__CreateBuffersStep(
    _InOut_ struct V3dViewCache* view)
{
    uint32_t i;
    oserr_t  status;

    for (i = 0; i < V3dViewCacheViews; i++) {
        status = V3dTestCreateBuffer(&view->Run, V3D_VIEW_CACHE_BUFFER_BYTES, "probe", &view->Buffers[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    NOTICE("%s: create-buffers: ok, %u buffers of %u bytes", view->Run.Result.Prefix, (uint32_t)V3dViewCacheViews,
           V3D_VIEW_CACHE_BUFFER_BYTES);
    return OS_EOK;
}

/**
 * @brief Queries one byte of the program's own memory, which is ordinary
 * cached memory. A query that calls it uncached cannot be trusted.
 */
static oserr_t
__CheckOrdinaryMemory(
    _InOut_ struct V3dViewCache* view)
{
    uint32_t pages;
    uint32_t firstOther;
    oserr_t  status;

    status = __QueryPages(view, 1, &pages, &view->Ordinary, &firstOther);
    if (status != OS_EOK) {
        V3dTestFail(&view->Run.Result, V3dTestStepViewCache, status,
                    "querying a page of the program's own memory failed: %u", status);
        return status;
    }
    if (view->Ordinary != V3dViewCacheCached) {
        V3dTestFail(&view->Run.Result, V3dTestStepViewCache, OS_EOK,
                    "the program's own ordinary memory reads as %s, so the memory query cannot be trusted",
                    V3dViewCachePolicyName(view->Ordinary));
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief The view-cache step: the check of ordinary memory, then the query
 * of each view, then the checks that hold on every machine.
 */
static oserr_t
__ViewCacheStep(
    _InOut_ struct V3dViewCache* view)
{
    struct __ViewQuery query = { .Test = view };
    oserr_t            status;

    status = __CheckOrdinaryMemory(view);
    if (status != OS_EOK) {
        return status;
    }

    query.Which = V3dViewCacheReadWrite;
    status = V3dTestWriteBuffer(&view->Run, V3dTestStepViewCache, &view->Buffers[V3dViewCacheReadWrite],
                                "first probe buffer", V3D_VIEW_CACHE_BUFFER_BYTES, __QueryView, &query);
    if (status != OS_EOK) {
        return status;
    }
    query.Which = V3dViewCacheReadOnly;
    status = V3dTestReadBuffer(&view->Run, &view->Buffers[V3dViewCacheReadOnly], "second probe buffer",
                               V3D_VIEW_CACHE_BUFFER_BYTES, __QueryView, &query);
    if (status != OS_EOK) {
        return status;
    }

    if (view->Views[V3dViewCacheReadWrite] == V3dViewCacheMixed ||
        view->Views[V3dViewCacheReadOnly] == V3dViewCacheMixed) {
        V3dTestFail(&view->Run.Result, V3dTestStepViewCache, OS_EOK,
                    "the pages of one view differ, but all storage of the driver has one policy");
        return OS_EUNKNOWN;
    }
    if (view->Views[V3dViewCacheReadWrite] != view->Views[V3dViewCacheReadOnly]) {
        V3dTestFail(&view->Run.Result, V3dTestStepViewCache, OS_EOK,
                    "the read and write view is %s and the read only view is %s, but one DMA context made both",
                    V3dViewCachePolicyName(view->Views[V3dViewCacheReadWrite]),
                    V3dViewCachePolicyName(view->Views[V3dViewCacheReadOnly]));
        return OS_EUNKNOWN;
    }

    NOTICE("%s: view-cache: ok, both views are %s", view->Run.Result.Prefix,
           V3dViewCachePolicyName(view->Views[V3dViewCacheReadOnly]));
    NOTICE("%s: view-cache: the GPU of the Raspberry Pi 4 and 5 does not see the CPU cache, so there the views "
           "must be uncached. The program cannot see the policy of the driver and does not check it.",
           view->Run.Result.Prefix);
    return OS_EOK;
}

void
V3dViewCacheRun(
    _Out_ struct V3dViewCache*           view,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    memset(view, 0, sizeof(*view));
    V3dTestRunInit(&view->Run, V3D_VIEW_CACHE_PREFIX, transport, waitNs);

    // Each step records its own failure.
    if (V3dTestOpen(&view->Run) == OS_EOK &&
        __CreateBuffersStep(view) == OS_EOK &&
        __ViewCacheStep(view) == OS_EOK) {
        view->Run.Result.Verdict = V3dTestPassed;
    }
    V3dTestReleaseAll(&view->Run);
}
