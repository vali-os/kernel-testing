/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 *
 * CPU data cache contents model for host tests.
 *
 * The model keeps two copies of each modelled physical page: the bytes in RAM,
 * and the bytes held by the CPU data cache. The cache is split into 64-byte
 * lines, the size ArchDataCacheLineSize reports in the fixtures. A line is
 * absent, clean (a copy of RAM from when it was filled) or dirty (it holds a
 * value that RAM does not have yet).
 *
 * Accesses:
 *   Cacheable:     a read returns the line if it is present, else RAM. A write
 *                  fills an absent line from RAM, then changes the line and
 *                  marks it dirty. RAM is not changed.
 *   Non-cacheable: reads and writes go straight to RAM. The cache is not
 *                  looked up, so a line for the same bytes stays as it is.
 *   Device:        the same as non-cacheable. A device never sees the CPU cache.
 *
 * Cache maintenance (by physical address, on every line the range touches):
 *   Clean:            a dirty line is written to RAM and stays as a clean line.
 *   Invalidate:       the line is dropped. A dirty value is lost.
 *   Clean+Invalidate: a dirty line is written to RAM, then the line is dropped.
 *
 * Events the hardware may cause at any time:
 *   Fill:  an absent line becomes a clean copy of RAM. This is a speculative
 *          fill through any cacheable alias, the kernel's identity window
 *          included. A present line is not changed.
 *   Evict: a clean line is dropped. A dirty line is written to RAM and dropped.
 * A test asks for them explicitly: CacheModelFill/CacheModelEvict on a range,
 * CacheModelFillAll/CacheModelEvictAll for the worst case, or
 * CacheModelRandomEvents with a fixed seed. The same seed always gives the same
 * events, so a test stays deterministic and must list the seeds it uses.
 * Reads never fill a line. A cached read that fills is the same as a fill
 * followed by a read, which the test can ask for.
 *
 * Views:
 * Production code writes memory with plain pointers (for example the memset in
 * __CommitMapping), so a single access cannot be trapped. A test therefore
 * gives each mapping of a modelled page a view: one page of host memory (the
 * window) that the code under test uses as the page's virtual address. A view
 * is cacheable or non-cacheable. The model writes into the window what a read
 * through the view returns, and keeps a copy of it (the snapshot). Every model
 * call first collects writes: each byte where the window differs from the
 * snapshot was written through that view since the last model call, and is
 * applied as a cacheable or non-cacheable write. Every model call ends by
 * writing the new read results into all windows. So a model call is the point
 * in time where writes through views take effect, and CacheModelSync is a
 * model call that does nothing else.
 *
 * What the model can show: whether a sequence of accesses, cache maintenance
 * and hardware events can leave RAM, a device read or a CPU read with other
 * bytes than expected, under any fill and eviction schedule the test asks for.
 *
 * What the model cannot show:
 *   - A write through a view that stores the byte value the view already
 *     showed. It is not seen, so it does not make the line dirty. Tests must
 *     write values that differ from what the view shows.
 *     This matters most for zeroing. A cacheable memset of 0 over a page
 *     whose RAM already holds zeros leaves no dirty line in the model. Real
 *     hardware has dirty zero lines then, and their later eviction can
 *     overwrite non-cacheable or device writes. So a test of a zeroing path
 *     must start the page's RAM with a non-zero value.
 *   - The order of writes made through different views between two model
 *     calls. They are applied in view slot order. Two views that write the
 *     same byte between two model calls stop the test with an assertion.
 *   - Reads through views. Production reads cannot be counted, so a read
 *     never fills a line. The window always shows what the next read returns.
 *   - What a real core does with an unexpected cache hit on a non-cacheable
 *     access, atomics or exclusives, barriers and write buffers, other
 *     cache levels, and caches of devices. RAM and one CPU data cache are all
 *     that is modelled.
 *   - Bytes outside the modelled pages. Cache maintenance skips them, and any
 *     other access to them stops the test.
 *
 * The including file must first include <assert.h>, <stdint.h>, <stddef.h>
 * and <string.h>. Only one source file of a test may include the model. Its
 * CacheModel* functions are not static, so a test need not use all of them.
 * The model does not define the ArchDataCache* functions. The including file
 * defines them and calls CacheModelClean, CacheModelInvalidate and
 * CacheModelCleanInvalidate, so it can also record the calls.
 */

#define CACHE_MODEL_LINE_SIZE      64
#define CACHE_MODEL_PAGE_SIZE      4096
#define CACHE_MODEL_LINES_PER_PAGE (CACHE_MODEL_PAGE_SIZE / CACHE_MODEL_LINE_SIZE)
#define CACHE_MODEL_PAGE_LIMIT     16
#define CACHE_MODEL_VIEW_LIMIT     32

enum CacheModelLineState {
    CacheModelLineAbsent,
    CacheModelLineClean,
    CacheModelLineDirty
};

enum CacheModelAccess {
    CacheModelAccessCacheable,
    CacheModelAccessNonCacheable,
    CacheModelAccessDevice
};

enum CacheModelViewState {
    CacheModelViewUnused,
    CacheModelViewMapped
};

// The line operations. The first three are cache maintenance, the last two are
// hardware events.
enum CacheModelLineOperation {
    CacheModelLineCleanOperation,
    CacheModelLineInvalidateOperation,
    CacheModelLineCleanInvalidateOperation,
    CacheModelLineFillOperation,
    CacheModelLineEvictOperation
};

/**
 * @brief One cache line. Data is valid only when State is not absent.
 */
struct CacheModelLine {
    enum CacheModelLineState State;
    uint8_t                  Data[CACHE_MODEL_LINE_SIZE];
};

/**
 * @brief One modelled physical page: its RAM bytes and its cache lines.
 * Physical is page aligned.
 */
struct CacheModelPage {
    uintptr_t             Physical;
    uint8_t               Ram[CACHE_MODEL_PAGE_SIZE];
    struct CacheModelLine Lines[CACHE_MODEL_LINES_PER_PAGE];
};

/**
 * @brief One mapping of a modelled page. Window is the host memory that code
 * under test reads and writes as the page. Snapshot holds what the model last
 * wrote into Window. Access is cacheable or non-cacheable.
 */
struct CacheModelView {
    enum CacheModelViewState State;
    enum CacheModelAccess    Access;
    uint8_t*                 Window;
    struct CacheModelPage*   Page;
    uint8_t                  Snapshot[CACHE_MODEL_PAGE_SIZE];
};

static struct CacheModelPage g_cacheModelPages[CACHE_MODEL_PAGE_LIMIT];
static int                   g_cacheModelPageCount;
static struct CacheModelView g_cacheModelViews[CACHE_MODEL_VIEW_LIMIT];
static uint32_t              g_cacheModelRandom;

static struct CacheModelPage*
__CacheModelFindPage(
    _In_ uintptr_t physical)
{
    uintptr_t base = physical & ~(uintptr_t)(CACHE_MODEL_PAGE_SIZE - 1);

    for (int i = 0; i < g_cacheModelPageCount; i++) {
        if (g_cacheModelPages[i].Physical == base) {
            return &g_cacheModelPages[i];
        }
    }
    return NULL;
}

// Byte accesses must stay inside modelled pages. A byte outside them means the
// test or the code under test touched memory the model knows nothing about.
static struct CacheModelPage*
__CacheModelPageOfByte(
    _In_ uintptr_t physical)
{
    struct CacheModelPage* page = __CacheModelFindPage(physical);

    assert(page != NULL);
    return page;
}

// Returns what an access of the given kind reads at one byte. It does not
// change the model.
static uint8_t
__CacheModelPeek(
    _In_ struct CacheModelPage* page,
    _In_ size_t                 offset,
    _In_ enum CacheModelAccess  access)
{
    struct CacheModelLine* line = &page->Lines[offset / CACHE_MODEL_LINE_SIZE];

    if (access == CacheModelAccessCacheable && line->State != CacheModelLineAbsent) {
        return line->Data[offset % CACHE_MODEL_LINE_SIZE];
    }
    return page->Ram[offset];
}

// Writes one byte. A cacheable write allocates the line from RAM first, as a
// write-back, write-allocate cache does.
static void
__CacheModelPoke(
    _In_ struct CacheModelPage* page,
    _In_ size_t                 offset,
    _In_ enum CacheModelAccess  access,
    _In_ uint8_t                value)
{
    struct CacheModelLine* line = &page->Lines[offset / CACHE_MODEL_LINE_SIZE];
    size_t                 lineStart = offset - (offset % CACHE_MODEL_LINE_SIZE);

    if (access != CacheModelAccessCacheable) {
        page->Ram[offset] = value;
        return;
    }
    if (line->State == CacheModelLineAbsent) {
        memcpy(line->Data, &page->Ram[lineStart], CACHE_MODEL_LINE_SIZE);
    }
    line->Data[offset % CACHE_MODEL_LINE_SIZE] = value;
    line->State = CacheModelLineDirty;
}

static void
__CacheModelLineApply(
    _In_ struct CacheModelPage*       page,
    _In_ int                          lineIndex,
    _In_ enum CacheModelLineOperation operation)
{
    struct CacheModelLine* line = &page->Lines[lineIndex];
    uint8_t*               ram = &page->Ram[lineIndex * CACHE_MODEL_LINE_SIZE];

    switch (operation) {
        case CacheModelLineCleanOperation: {
            if (line->State == CacheModelLineDirty) {
                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);
                line->State = CacheModelLineClean;
            }
        } break;

        case CacheModelLineInvalidateOperation: {
            line->State = CacheModelLineAbsent;
        } break;

        case CacheModelLineCleanInvalidateOperation:
        case CacheModelLineEvictOperation: {
            // An eviction and a clean and invalidate have the same result on
            // one line. They differ only in who decides that it happens.
            if (line->State == CacheModelLineDirty) {
                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);
            }
            line->State = CacheModelLineAbsent;
        } break;

        case CacheModelLineFillOperation: {
            if (line->State == CacheModelLineAbsent) {
                memcpy(line->Data, ram, CACHE_MODEL_LINE_SIZE);
                line->State = CacheModelLineClean;
            }
        } break;

        default:
            assert(!"unknown cache model line operation");
            break;
    }
}

// Applies an operation to every line that [physical, physical + length)
// touches, as cache maintenance by address works on whole lines. Lines of
// pages that are not modelled are skipped.
static void
__CacheModelRangeApply(
    _In_ uintptr_t                    physical,
    _In_ size_t                       length,
    _In_ enum CacheModelLineOperation operation)
{
    uintptr_t              address;
    uintptr_t              end;
    struct CacheModelPage* page;

    if (length == 0) {
        return;
    }
    address = physical & ~(uintptr_t)(CACHE_MODEL_LINE_SIZE - 1);
    end = physical + length;
    for (; address < end; address += CACHE_MODEL_LINE_SIZE) {
        page = __CacheModelFindPage(address);
        if (page == NULL) {
            continue;
        }
        __CacheModelLineApply(
            page,
            (int)((address - page->Physical) / CACHE_MODEL_LINE_SIZE),
            operation
        );
    }
}

static int
__CacheModelViewChanged(
    _In_ struct CacheModelView* view,
    _In_ size_t                 offset)
{
    return view->Window[offset] != view->Snapshot[offset];
}

// Finds the writes made through views since the last model call and applies
// them. See "Views" at the top of this file.
static void
__CacheModelCollectWrites(void)
{
    struct CacheModelView* view;
    struct CacheModelView* other;

    // Two views that wrote the same byte would make the result depend on an
    // order the model cannot know.
    for (int i = 0; i < CACHE_MODEL_VIEW_LIMIT; i++) {
        view = &g_cacheModelViews[i];
        if (view->State != CacheModelViewMapped) {
            continue;
        }
        for (int j = i + 1; j < CACHE_MODEL_VIEW_LIMIT; j++) {
            other = &g_cacheModelViews[j];
            if (other->State != CacheModelViewMapped || other->Page != view->Page) {
                continue;
            }
            for (size_t offset = 0; offset < CACHE_MODEL_PAGE_SIZE; offset++) {
                assert(!(__CacheModelViewChanged(view, offset) && __CacheModelViewChanged(other, offset)));
            }
        }
    }

    for (int i = 0; i < CACHE_MODEL_VIEW_LIMIT; i++) {
        view = &g_cacheModelViews[i];
        if (view->State != CacheModelViewMapped) {
            continue;
        }
        for (size_t offset = 0; offset < CACHE_MODEL_PAGE_SIZE; offset++) {
            if (__CacheModelViewChanged(view, offset)) {
                __CacheModelPoke(view->Page, offset, view->Access, view->Window[offset]);
            }
        }
    }
}

// Writes what a read through each view returns into its window.
static void
__CacheModelRefreshViews(void)
{
    struct CacheModelView* view;

    for (int i = 0; i < CACHE_MODEL_VIEW_LIMIT; i++) {
        view = &g_cacheModelViews[i];
        if (view->State != CacheModelViewMapped) {
            continue;
        }
        for (size_t offset = 0; offset < CACHE_MODEL_PAGE_SIZE; offset++) {
            view->Snapshot[offset] = __CacheModelPeek(view->Page, offset, view->Access);
        }
        memcpy(view->Window, view->Snapshot, CACHE_MODEL_PAGE_SIZE);
    }
}

/**
 * @brief Forgets all pages and views. Views must not be in use by code under
 * test any more.
 */
void
CacheModelReset(void)
{
    memset(g_cacheModelPages, 0, sizeof(g_cacheModelPages));
    memset(g_cacheModelViews, 0, sizeof(g_cacheModelViews));
    g_cacheModelPageCount = 0;
    g_cacheModelRandom = 0;
}

/**
 * @brief Adds a page to the model with every RAM byte set to ramValue and no
 * cache line present.
 *
 * @param physical Page aligned physical address. It must not be modelled yet.
 * @param ramValue The value of every RAM byte of the page.
 */
void
CacheModelAddPage(
    _In_ uintptr_t physical,
    _In_ uint8_t   ramValue)
{
    struct CacheModelPage* page;

    assert((physical % CACHE_MODEL_PAGE_SIZE) == 0);
    assert(__CacheModelFindPage(physical) == NULL);
    assert(g_cacheModelPageCount < CACHE_MODEL_PAGE_LIMIT);
    page = &g_cacheModelPages[g_cacheModelPageCount++];
    memset(page, 0, sizeof(*page));
    page->Physical = physical;
    memset(page->Ram, ramValue, CACHE_MODEL_PAGE_SIZE);
}

/**
 * @brief Collects writes through views and refreshes them. Call it where the
 * writes of the code under test must have taken effect.
 */
void
CacheModelSync(void)
{
    __CacheModelCollectWrites();
    __CacheModelRefreshViews();
}

/**
 * @brief Starts a view of one modelled page. On return the window shows what a
 * read through the view returns.
 *
 * @param window One page of host memory. It must not be another view's window.
 * @param physical Page aligned physical address of a modelled page.
 * @param access CacheModelAccessCacheable or CacheModelAccessNonCacheable.
 */
void
CacheModelMapView(
    _In_ void*                 window,
    _In_ uintptr_t             physical,
    _In_ enum CacheModelAccess access)
{
    struct CacheModelView* view = NULL;

    assert(window != NULL && (physical % CACHE_MODEL_PAGE_SIZE) == 0);
    assert(access == CacheModelAccessCacheable || access == CacheModelAccessNonCacheable);
    __CacheModelCollectWrites();
    for (int i = 0; i < CACHE_MODEL_VIEW_LIMIT; i++) {
        if (g_cacheModelViews[i].State == CacheModelViewMapped) {
            assert(g_cacheModelViews[i].Window != window);
        } else if (view == NULL) {
            view = &g_cacheModelViews[i];
        }
    }
    assert(view != NULL);
    view->State = CacheModelViewMapped;
    view->Access = access;
    view->Window = window;
    view->Page = __CacheModelPageOfByte(physical);
    __CacheModelRefreshViews();
}

/**
 * @brief Ends the view whose window starts at the given address. Writes made
 * through it before this call take effect. The window keeps its last content,
 * and later changes to it are not seen.
 *
 * @param window The window passed to CacheModelMapView.
 */
void
CacheModelUnmapView(
    _In_ void* window)
{
    __CacheModelCollectWrites();
    for (int i = 0; i < CACHE_MODEL_VIEW_LIMIT; i++) {
        if (g_cacheModelViews[i].State == CacheModelViewMapped && g_cacheModelViews[i].Window == window) {
            g_cacheModelViews[i].State = CacheModelViewUnused;
            __CacheModelRefreshViews();
            return;
        }
    }
    assert(!"unmapped a window the cache model does not know");
}

/**
 * @brief Returns 1 when the window belongs to a mapped view, otherwise 0.
 */
int
CacheModelIsView(
    _In_ const void* window)
{
    for (int i = 0; i < CACHE_MODEL_VIEW_LIMIT; i++) {
        if (g_cacheModelViews[i].State == CacheModelViewMapped && g_cacheModelViews[i].Window == window) {
            return 1;
        }
    }
    return 0;
}

/**
 * @brief Writes bytes through an alias of the given kind, without a view.
 *
 * @param physical First physical byte. All bytes must be modelled.
 * @param access The kind of access.
 * @param data The bytes to write.
 * @param length Number of bytes.
 */
void
CacheModelWrite(
    _In_ uintptr_t             physical,
    _In_ enum CacheModelAccess access,
    _In_ const void*           data,
    _In_ size_t                length)
{
    const uint8_t*         bytes = data;
    struct CacheModelPage* page;

    __CacheModelCollectWrites();
    for (size_t i = 0; i < length; i++) {
        page = __CacheModelPageOfByte(physical + i);
        __CacheModelPoke(page, physical + i - page->Physical, access, bytes[i]);
    }
    __CacheModelRefreshViews();
}

/**
 * @brief Writes one value to a range of bytes through an alias of the given
 * kind, without a view. See CacheModelWrite.
 */
void
CacheModelWriteValue(
    _In_ uintptr_t             physical,
    _In_ enum CacheModelAccess access,
    _In_ uint8_t               value,
    _In_ size_t                length)
{
    struct CacheModelPage* page;

    __CacheModelCollectWrites();
    for (size_t i = 0; i < length; i++) {
        page = __CacheModelPageOfByte(physical + i);
        __CacheModelPoke(page, physical + i - page->Physical, access, value);
    }
    __CacheModelRefreshViews();
}

/**
 * @brief Reads bytes as an access of the given kind sees them. The read does
 * not fill lines and does not change the model.
 *
 * @param physical First physical byte. All bytes must be modelled.
 * @param access The kind of access.
 * @param data Receives length bytes.
 * @param length Number of bytes.
 */
void
CacheModelRead(
    _In_  uintptr_t             physical,
    _In_  enum CacheModelAccess access,
    _Out_ void*                 data,
    _In_  size_t                length)
{
    uint8_t*               bytes = data;
    struct CacheModelPage* page;

    CacheModelSync();
    for (size_t i = 0; i < length; i++) {
        page = __CacheModelPageOfByte(physical + i);
        bytes[i] = __CacheModelPeek(page, physical + i - page->Physical, access);
    }
}

/**
 * @brief Returns the number of bytes in the range that an access of the
 * given kind reads as value. A test compares it with the length for "all
 * bytes read as value", or with 0 for "no byte reads as value".
 */
size_t
CacheModelCountReads(
    _In_ uintptr_t             physical,
    _In_ enum CacheModelAccess access,
    _In_ uint8_t               value,
    _In_ size_t                length)
{
    struct CacheModelPage* page;
    size_t                 count = 0;

    CacheModelSync();
    for (size_t i = 0; i < length; i++) {
        page = __CacheModelPageOfByte(physical + i);
        if (__CacheModelPeek(page, physical + i - page->Physical, access) == value) {
            count++;
        }
    }
    return count;
}

/**
 * @brief Returns 1 when RAM holds exactly the expected bytes, otherwise 0.
 */
int
CacheModelRamEquals(
    _In_ uintptr_t   physical,
    _In_ const void* expected,
    _In_ size_t      length)
{
    const uint8_t*         bytes = expected;
    struct CacheModelPage* page;

    CacheModelSync();
    for (size_t i = 0; i < length; i++) {
        page = __CacheModelPageOfByte(physical + i);
        if (page->Ram[physical + i - page->Physical] != bytes[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * @brief Returns the number of lines in the state among the lines that
 * [physical, physical + length) touches. Lines of pages that are not
 * modelled are not counted.
 */
int
CacheModelCountLines(
    _In_ uintptr_t                physical,
    _In_ size_t                   length,
    _In_ enum CacheModelLineState state)
{
    uintptr_t              address;
    uintptr_t              end;
    struct CacheModelPage* page;
    int                    count = 0;

    CacheModelSync();
    if (length == 0) {
        return 0;
    }
    address = physical & ~(uintptr_t)(CACHE_MODEL_LINE_SIZE - 1);
    end = physical + length;
    for (; address < end; address += CACHE_MODEL_LINE_SIZE) {
        page = __CacheModelFindPage(address);
        if (page == NULL) {
            continue;
        }
        if (page->Lines[(address - page->Physical) / CACHE_MODEL_LINE_SIZE].State == state) {
            count++;
        }
    }
    return count;
}

/**
 * @brief Returns the number of dirty lines in the range.
 */
int
CacheModelCountDirtyLines(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    return CacheModelCountLines(physical, length, CacheModelLineDirty);
}

/**
 * @brief Returns the number of present (clean or dirty) lines in the range.
 */
int
CacheModelCountPresentLines(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    return CacheModelCountLines(physical, length, CacheModelLineClean) +
           CacheModelCountLines(physical, length, CacheModelLineDirty);
}

/**
 * @brief Cache maintenance: clean every line the range touches.
 */
void
CacheModelClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __CacheModelCollectWrites();
    __CacheModelRangeApply(physical, length, CacheModelLineCleanOperation);
    __CacheModelRefreshViews();
}

/**
 * @brief Cache maintenance: invalidate every line the range touches.
 */
void
CacheModelInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __CacheModelCollectWrites();
    __CacheModelRangeApply(physical, length, CacheModelLineInvalidateOperation);
    __CacheModelRefreshViews();
}

/**
 * @brief Cache maintenance: clean and invalidate every line the range touches.
 */
void
CacheModelCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __CacheModelCollectWrites();
    __CacheModelRangeApply(physical, length, CacheModelLineCleanInvalidateOperation);
    __CacheModelRefreshViews();
}

/**
 * @brief Hardware event: speculatively fill every absent line the range touches.
 */
void
CacheModelFill(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __CacheModelCollectWrites();
    __CacheModelRangeApply(physical, length, CacheModelLineFillOperation);
    __CacheModelRefreshViews();
}

/**
 * @brief Hardware event: evict every line the range touches.
 */
void
CacheModelEvict(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __CacheModelCollectWrites();
    __CacheModelRangeApply(physical, length, CacheModelLineEvictOperation);
    __CacheModelRefreshViews();
}

/**
 * @brief Worst case: fill every absent line of every modelled page.
 */
void
CacheModelFillAll(void)
{
    __CacheModelCollectWrites();
    for (int i = 0; i < g_cacheModelPageCount; i++) {
        for (int line = 0; line < CACHE_MODEL_LINES_PER_PAGE; line++) {
            __CacheModelLineApply(&g_cacheModelPages[i], line, CacheModelLineFillOperation);
        }
    }
    __CacheModelRefreshViews();
}

/**
 * @brief Worst case: evict every line of every modelled page.
 */
void
CacheModelEvictAll(void)
{
    __CacheModelCollectWrites();
    for (int i = 0; i < g_cacheModelPageCount; i++) {
        for (int line = 0; line < CACHE_MODEL_LINES_PER_PAGE; line++) {
            __CacheModelLineApply(&g_cacheModelPages[i], line, CacheModelLineEvictOperation);
        }
    }
    __CacheModelRefreshViews();
}

// xorshift32. It is small and gives the same sequence for the same seed on
// every host.
static uint32_t
__CacheModelNextRandom(void)
{
    uint32_t value = g_cacheModelRandom;

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    g_cacheModelRandom = value;
    return value;
}

/**
 * @brief Hardware events from a pseudo-random schedule: count events, each a
 * fill or an eviction of one random line of one random modelled page.
 *
 * @param seed Non-zero seed. The same seed and model state always give the
 *             same events.
 * @param count Number of events.
 */
void
CacheModelRandomEvents(
    _In_ uint32_t seed,
    _In_ int      count)
{
    struct CacheModelPage* page;
    uint32_t               value;
    int                    line;

    assert(seed != 0 && g_cacheModelPageCount != 0);
    g_cacheModelRandom = seed;
    __CacheModelCollectWrites();
    for (int i = 0; i < count; i++) {
        value = __CacheModelNextRandom();
        page = &g_cacheModelPages[value % (uint32_t)g_cacheModelPageCount];
        value = __CacheModelNextRandom();
        line = (int)(value % CACHE_MODEL_LINES_PER_PAGE);
        __CacheModelLineApply(
            page,
            line,
            (value & 0x100) ? CacheModelLineEvictOperation : CacheModelLineFillOperation
        );
    }
    __CacheModelRefreshViews();
}
