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
 * Tests of the CPU data cache contents model (cache_model.inc) itself.
 * cache_model_test.py also builds this file against mutated copies of the
 * model, and each copy must stop at an assertion here.
 */

#include <os/osdefs.h>
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifndef CACHE_MODEL_SOURCE
#define CACHE_MODEL_SOURCE "cache_model.inc"
#endif
#include CACHE_MODEL_SOURCE

// Two modelled pages. Their RAM starts as RAM_START in every byte, a value no
// test writes, so each write shows.
#define PAGE0     0x80000000UL
#define PAGE1     0x80001000UL
#define RAM_START 0x11
#define LINE      CACHE_MODEL_LINE_SIZE
#define PAGE      CACHE_MODEL_PAGE_SIZE

// Seeds of the pseudo-random fill and eviction schedules.
static const uint32_t g_seeds[] = { 0x1, 0x2a, 0x1234, 0xc0ffee };

// Host memory used as the windows of views.
static _Alignas(4096) uint8_t g_windows[2][PAGE];

static void
__Start(void)
{
    CacheModelReset();
    CacheModelAddPage(PAGE0, RAM_START);
    CacheModelAddPage(PAGE1, RAM_START);
}

// A cacheable write stays in the cache. Fills do not write it out. Only a
// clean or an eviction puts it in RAM.
static void
__TestDirtyLineReachesRamOnlyOnCleanOrEviction(void)
{
    __Start();
    CacheModelWriteValue(PAGE0, CacheModelAccessCacheable, 0xa1, 2 * LINE);
    assert(CacheModelCountDirtyLines(PAGE0, PAGE) == 2);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, 0xa1, 2 * LINE) == 2 * LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessNonCacheable, RAM_START, PAGE) == PAGE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, RAM_START, PAGE) == PAGE);

    CacheModelFillAll();
    assert(CacheModelCountDirtyLines(PAGE0, PAGE) == 2);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, RAM_START, PAGE) == PAGE);

    // A clean of a range that only partly covers a line still cleans the
    // whole line, as maintenance by address works on lines.
    CacheModelClean(PAGE0 + LINE - 4, 2);
    assert(CacheModelCountLines(PAGE0, LINE, CacheModelLineClean) == 1);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xa1, LINE) == LINE);
    assert(CacheModelCountReads(PAGE0 + LINE, CacheModelAccessDevice, RAM_START, LINE) == LINE);
    assert(CacheModelCountDirtyLines(PAGE0, PAGE) == 1);

    CacheModelEvict(PAGE0 + LINE, 1);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xa1, 2 * LINE) == 2 * LINE);
    assert(CacheModelCountDirtyLines(PAGE0, PAGE) == 0);
    assert(CacheModelCountLines(PAGE0 + LINE, LINE, CacheModelLineAbsent) == 1);

    // Maintenance of an unaligned range touches every line it overlaps.
    CacheModelWriteValue(PAGE1, CacheModelAccessCacheable, 0xa2, 2 * LINE);
    CacheModelClean(PAGE1 + LINE - 4, 8);
    assert(CacheModelCountLines(PAGE1, 2 * LINE, CacheModelLineClean) == 2);
    assert(CacheModelCountReads(PAGE1, CacheModelAccessDevice, 0xa2, 2 * LINE) == 2 * LINE);
}

// An invalidate drops a dirty line without writing it to RAM.
static void
__TestInvalidateLosesDirtyValue(void)
{
    __Start();
    CacheModelWriteValue(PAGE0 + LINE, CacheModelAccessCacheable, 0xb2, LINE);
    CacheModelInvalidate(PAGE0 + LINE, LINE);
    assert(CacheModelCountPresentLines(PAGE0, PAGE) == 0);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, RAM_START, PAGE) == PAGE);
    CacheModelEvictAll();
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, RAM_START, PAGE) == PAGE);
}

// A non-cacheable write does not look up the cache. A clean line for the same
// bytes stays, and a cacheable read returns its stale bytes until the line is
// invalidated.
static void
__TestStaleLineAfterNonCacheableWrite(void)
{
    __Start();
    CacheModelFill(PAGE0, LINE);
    CacheModelWriteValue(PAGE0, CacheModelAccessNonCacheable, 0xc3, LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, RAM_START, LINE) == LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessNonCacheable, 0xc3, LINE) == LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xc3, LINE) == LINE);
    CacheModelInvalidate(PAGE0, LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, 0xc3, LINE) == LINE);

    // The same through two views of one page. The cacheable window shows the
    // stale line after the write through the non-cacheable window.
    CacheModelMapView(g_windows[0], PAGE1, CacheModelAccessCacheable);
    CacheModelMapView(g_windows[1], PAGE1, CacheModelAccessNonCacheable);
    CacheModelFill(PAGE1, LINE);
    memset(g_windows[1], 0xc4, LINE);
    CacheModelSync();
    assert(g_windows[0][0] == RAM_START && g_windows[0][LINE - 1] == RAM_START);
    assert(g_windows[1][0] == 0xc4);
    assert(CacheModelCountPresentLines(PAGE1, PAGE) == 1);
    CacheModelInvalidate(PAGE1, LINE);
    assert(g_windows[0][0] == 0xc4 && g_windows[0][LINE - 1] == 0xc4);
    CacheModelUnmapView(g_windows[0]);
    CacheModelUnmapView(g_windows[1]);
}

// Records, for each line of PAGE0, what RAM holds now and the dirty value if
// the line is dirty.
struct __LineRecord {
    uint8_t                  Ram[LINE];
    enum CacheModelLineState State;
    uint8_t                  Data[LINE];
};

static void
__RecordLines(
    _Out_ struct __LineRecord* records)
{
    for (int i = 0; i < CACHE_MODEL_LINES_PER_PAGE; i++) {
        CacheModelRead(PAGE0 + i * LINE, CacheModelAccessDevice, records[i].Ram, LINE);
        CacheModelRead(PAGE0 + i * LINE, CacheModelAccessCacheable, records[i].Data, LINE);
        records[i].State = CacheModelLineAbsent;
        if (CacheModelCountDirtyLines(PAGE0 + i * LINE, LINE) != 0) {
            records[i].State = CacheModelLineDirty;
        } else if (CacheModelCountPresentLines(PAGE0 + i * LINE, LINE) != 0) {
            records[i].State = CacheModelLineClean;
        }
    }
}

// Fills never change RAM and never change a dirty value. Under any schedule
// RAM only changes where a line was dirty, and then to the dirty value.
static void
__TestFillsNeverChangeRam(void)
{
    struct __LineRecord before[CACHE_MODEL_LINES_PER_PAGE];
    uint8_t             ram[LINE];
    int                 dirtyBefore;
    int                 changedLines;

    for (size_t seed = 0; seed < sizeof(g_seeds) / sizeof(g_seeds[0]); seed++) {
        CacheModelReset();
        CacheModelAddPage(PAGE0, RAM_START);

        // Lines 0 to 15 dirty, lines 16 to 31 clean and stale, the rest absent.
        CacheModelWriteValue(PAGE0, CacheModelAccessCacheable, 0xd4, 16 * LINE);
        CacheModelFill(PAGE0 + 16 * LINE, 16 * LINE);
        CacheModelWriteValue(PAGE0 + 16 * LINE, CacheModelAccessNonCacheable, 0xd5, 16 * LINE);
        __RecordLines(before);

        CacheModelFillAll();
        assert(CacheModelCountDirtyLines(PAGE0, PAGE) == 16);
        assert(CacheModelCountPresentLines(PAGE0, PAGE) == CACHE_MODEL_LINES_PER_PAGE);
        for (int i = 0; i < CACHE_MODEL_LINES_PER_PAGE; i++) {
            assert(CacheModelRamEquals(PAGE0 + i * LINE, before[i].Ram, LINE));
            CacheModelRead(PAGE0 + i * LINE, CacheModelAccessCacheable, ram, LINE);
            if (before[i].State == CacheModelLineDirty) {
                assert(memcmp(ram, before[i].Data, LINE) == 0);
            }
        }

        // Absent lines again outside the dirty ones, so the schedule has lines
        // to fill as well as lines to evict.
        CacheModelInvalidate(PAGE0 + 16 * LINE, PAGE - 16 * LINE);
        dirtyBefore = CacheModelCountDirtyLines(PAGE0, PAGE);
        CacheModelRandomEvents(g_seeds[seed], 4 * CACHE_MODEL_LINES_PER_PAGE);

        // The schedule must reach both events, or it would show nothing.
        assert(CacheModelCountDirtyLines(PAGE0, PAGE) < dirtyBefore);
        assert(CacheModelCountLines(PAGE0 + 16 * LINE, PAGE - 16 * LINE, CacheModelLineClean) != 0);

        changedLines = 0;
        for (int i = 0; i < CACHE_MODEL_LINES_PER_PAGE; i++) {
            if (CacheModelRamEquals(PAGE0 + i * LINE, before[i].Ram, LINE)) {
                continue;
            }
            assert(before[i].State == CacheModelLineDirty);
            assert(CacheModelRamEquals(PAGE0 + i * LINE, before[i].Data, LINE));
            changedLines++;
        }
        assert(changedLines == dirtyBefore - CacheModelCountDirtyLines(PAGE0, PAGE));
        printf("cache model: seed 0x%x evicted %d of %d dirty lines\n",
               g_seeds[seed], changedLines, dirtyBefore);
    }
}

// A dirty line written back after a later non-cacheable write puts the older
// value in RAM. A clean between the two writes prevents that.
static void
__TestCleanBeforeNonCacheableWrite(void)
{
    uint8_t pattern[LINE];

    // Without the clean the earlier cacheable write wins.
    __Start();
    CacheModelWriteValue(PAGE0, CacheModelAccessCacheable, 0xe1, LINE);
    CacheModelWriteValue(PAGE0, CacheModelAccessNonCacheable, 0xe2, LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xe2, LINE) == LINE);
    CacheModelEvictAll();
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xe1, LINE) == LINE);

    // With the clean the later non-cacheable write stays, under every schedule.
    for (size_t seed = 0; seed < sizeof(g_seeds) / sizeof(g_seeds[0]); seed++) {
        __Start();
        CacheModelWriteValue(PAGE0, CacheModelAccessCacheable, 0xe1, LINE);
        CacheModelClean(PAGE0, LINE);
        CacheModelWriteValue(PAGE0, CacheModelAccessNonCacheable, 0xe2, LINE);
        CacheModelRandomEvents(g_seeds[seed], 4 * CACHE_MODEL_LINES_PER_PAGE);
        CacheModelEvictAll();
        assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xe2, LINE) == LINE);
    }

    // A clean and invalidate keeps the later write as well, and also leaves no
    // stale line for a cacheable read.
    __Start();
    for (int i = 0; i < LINE; i++) {
        pattern[i] = (uint8_t)(0x80 + i);
    }
    CacheModelWrite(PAGE0, CacheModelAccessCacheable, pattern, LINE);
    CacheModelCleanInvalidate(PAGE0, LINE);
    assert(CacheModelRamEquals(PAGE0, pattern, LINE));
    assert(CacheModelCountPresentLines(PAGE0, PAGE) == 0);
    CacheModelWriteValue(PAGE0, CacheModelAccessNonCacheable, 0xe3, LINE);
    CacheModelFillAll();
    CacheModelEvictAll();
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, 0xe3, LINE) == LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0xe3, LINE) == LINE);
}

// Writes through windows take effect at the next model call, cacheable ones in
// the cache and non-cacheable ones in RAM.
static void
__TestViewsCaptureWrites(void)
{
    __Start();
    CacheModelMapView(g_windows[0], PAGE0, CacheModelAccessCacheable);
    CacheModelMapView(g_windows[1], PAGE1, CacheModelAccessNonCacheable);
    assert(g_windows[0][0] == RAM_START && g_windows[1][PAGE - 1] == RAM_START);

    memset(g_windows[0], 0x5a, PAGE);
    memset(g_windows[1], 0x6b, 100);
    CacheModelSync();
    assert(CacheModelCountDirtyLines(PAGE0, PAGE) == CACHE_MODEL_LINES_PER_PAGE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, RAM_START, PAGE) == PAGE);
    assert(CacheModelCountPresentLines(PAGE1, PAGE) == 0);
    assert(CacheModelCountReads(PAGE1, CacheModelAccessDevice, 0x6b, 100) == 100);
    assert(CacheModelCountReads(PAGE1 + 100, CacheModelAccessDevice, RAM_START, PAGE - 100) == PAGE - 100);

    // Writes made right before the view ends still count.
    g_windows[0][7] = 0x7c;
    CacheModelUnmapView(g_windows[0]);
    assert(CacheModelIsView(g_windows[0]) == 0 && CacheModelIsView(g_windows[1]) == 1);
    CacheModelEvictAll();
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0x5a, PAGE) == PAGE - 1);
    assert(CacheModelCountReads(PAGE0 + 7, CacheModelAccessDevice, 0x7c, 1) == 1);

    // A write of the value a cacheable window already shows is not seen, so
    // the line stays clean. This is a limit of the model, written down in
    // cache_model.inc.
    CacheModelMapView(g_windows[0], PAGE1, CacheModelAccessCacheable);
    CacheModelFill(PAGE1, LINE);
    g_windows[0][0] = 0x6b;
    CacheModelSync();
    assert(CacheModelCountLines(PAGE1, LINE, CacheModelLineClean) == 1);
    CacheModelUnmapView(g_windows[0]);
    CacheModelUnmapView(g_windows[1]);
}

// A cacheable write to an absent line first fills the line from RAM. The
// bytes around the written ones keep RAM's value, in the cache and, after the
// line is evicted, in RAM.
static void
__TestCacheableWriteFillsLineFromRam(void)
{
    uint8_t pattern[LINE];
    uint8_t written[4] = { 0xf0, 0xf1, 0xf2, 0xf3 };
    uint8_t expected[LINE];
    uint8_t read[LINE];

    __Start();
    for (int i = 0; i < LINE; i++) {
        pattern[i] = (uint8_t)(0x20 + i);
    }
    memcpy(expected, pattern, LINE);
    memcpy(&expected[30], written, sizeof(written));

    // Through CacheModelWrite.
    CacheModelWrite(PAGE0, CacheModelAccessNonCacheable, pattern, LINE);
    assert(CacheModelCountPresentLines(PAGE0, LINE) == 0);
    CacheModelWrite(PAGE0 + 30, CacheModelAccessCacheable, written, sizeof(written));
    CacheModelRead(PAGE0, CacheModelAccessCacheable, read, LINE);
    assert(memcmp(read, expected, LINE) == 0);
    assert(CacheModelRamEquals(PAGE0, pattern, LINE));
    CacheModelEvict(PAGE0, LINE);
    assert(CacheModelRamEquals(PAGE0, expected, LINE));

    // Through a partial memset in a cacheable window.
    CacheModelWrite(PAGE1, CacheModelAccessNonCacheable, pattern, LINE);
    CacheModelMapView(g_windows[0], PAGE1, CacheModelAccessCacheable);
    memset(&g_windows[0][10], 0xf5, 5);
    memcpy(expected, pattern, LINE);
    memset(&expected[10], 0xf5, 5);
    CacheModelRead(PAGE1, CacheModelAccessCacheable, read, LINE);
    assert(memcmp(read, expected, LINE) == 0);
    assert(CacheModelCountDirtyLines(PAGE1, PAGE) == 1);
    CacheModelUnmapView(g_windows[0]);
    CacheModelEvictAll();
    assert(CacheModelRamEquals(PAGE1, expected, LINE));
}

// An eviction drops a clean line too. A cacheable read then returns RAM.
static void
__TestEvictionDropsCleanLine(void)
{
    __Start();
    CacheModelFill(PAGE0, LINE);
    CacheModelWriteValue(PAGE0, CacheModelAccessNonCacheable, 0x33, LINE);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, RAM_START, LINE) == LINE);
    CacheModelEvict(PAGE0, LINE);
    assert(CacheModelCountPresentLines(PAGE0, PAGE) == 0);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessCacheable, 0x33, LINE) == LINE);
}

// The worst case calls cover every modelled page, not only the first.
static void
__TestWorstCaseCoversEveryPage(void)
{
    __Start();
    CacheModelFillAll();
    assert(CacheModelCountLines(PAGE0, PAGE, CacheModelLineClean) == CACHE_MODEL_LINES_PER_PAGE);
    assert(CacheModelCountLines(PAGE1, PAGE, CacheModelLineClean) == CACHE_MODEL_LINES_PER_PAGE);

    CacheModelWriteValue(PAGE0, CacheModelAccessCacheable, 0x44, PAGE);
    CacheModelWriteValue(PAGE1, CacheModelAccessCacheable, 0x55, PAGE);
    CacheModelEvictAll();
    assert(CacheModelCountPresentLines(PAGE0, 2 * PAGE) == 0);
    assert(CacheModelCountReads(PAGE0, CacheModelAccessDevice, 0x44, PAGE) == PAGE);
    assert(CacheModelCountReads(PAGE1, CacheModelAccessDevice, 0x55, PAGE) == PAGE);
}

// Runs one schedule from a fixed starting state and records the state of
// every line of both pages afterwards.
static void
__RunSchedule(
    _In_  uint32_t                  seed,
    _Out_ enum CacheModelLineState* states)
{
    __Start();
    CacheModelWriteValue(PAGE0, CacheModelAccessCacheable, 0x66, PAGE);
    CacheModelRandomEvents(seed, CACHE_MODEL_LINES_PER_PAGE);
    for (int i = 0; i < 2 * CACHE_MODEL_LINES_PER_PAGE; i++) {
        states[i] = CacheModelLineAbsent;
        if (CacheModelCountDirtyLines(PAGE0 + i * LINE, LINE) != 0) {
            states[i] = CacheModelLineDirty;
        } else if (CacheModelCountPresentLines(PAGE0 + i * LINE, LINE) != 0) {
            states[i] = CacheModelLineClean;
        }
    }
}

// The seed decides the schedule. The same seed gives the same events, and
// different seeds give different events from the same starting state.
static void
__TestSeedDecidesSchedule(void)
{
    enum CacheModelLineState first[2 * CACHE_MODEL_LINES_PER_PAGE];
    enum CacheModelLineState again[2 * CACHE_MODEL_LINES_PER_PAGE];
    enum CacheModelLineState other[2 * CACHE_MODEL_LINES_PER_PAGE];

    __RunSchedule(g_seeds[0], first);
    __RunSchedule(g_seeds[0], again);
    __RunSchedule(g_seeds[1], other);
    assert(memcmp(first, again, sizeof(first)) == 0);
    assert(memcmp(first, other, sizeof(first)) != 0);
}

int
main(void)
{
    __TestDirtyLineReachesRamOnlyOnCleanOrEviction();
    __TestInvalidateLosesDirtyValue();
    __TestStaleLineAfterNonCacheableWrite();
    __TestFillsNeverChangeRam();
    __TestCleanBeforeNonCacheableWrite();
    __TestViewsCaptureWrites();
    __TestCacheableWriteFillsLineFromRam();
    __TestEvictionDropsCleanLine();
    __TestWorstCaseCoversEveryPage();
    __TestSeedDecidesSchedule();
    puts("cache model: line states, maintenance, fills, evictions and views passed");
    return 0;
}
