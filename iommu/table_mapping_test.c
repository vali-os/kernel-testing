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
 * IOMMU Mapping Steps Tests
 * Drives the shared install, remove and destroy steps with a fake backend.
 * The page table builder, the deadline and the four backend calls are
 * replaced by fakes that write every call into one event list, so a test can
 * compare the order of the calls with the order the steps promise. Any fake
 * can be told to stop at its n-th call with a chosen status. The fake
 * invalidation can stop before or after it was sent, the way a hardware queue
 * times out. Every case runs once with a WaitReady call and once without.
 */

#include "../../kernel/memory/dma/iommu/mapping.h"
#include <assert.h>
#include <log.h>
#include <stdio.h>
#include <string.h>

#define __PAGE       4096U
#define __PAGES      3U
#define __TIMEOUT    5000000ULL
#define __MAX_EVENTS 64U

// Every call the steps can make. The poll of the leaf loops shows up as
// __EventDeadline, one per leaf.
enum __Event {
    __EventBegin,             // DMAIOMMUDeadlineBegin
    __EventDeadline,          // DMAIOMMUDeadlineExpired
    __EventWaitReady,         // ops->WaitReady
    __EventCheck,             // ops->Check
    __EventWriteLeaf,         // one leaf written by DMAIOMMUPageTableWriteLeaves
    __EventClearLeaf,         // one leaf cleared by DMAIOMMUPageTableClearLeaves
    __EventBarrier,           // table->Unit->Barrier
    __EventInvalidateNew,     // ops->Invalidate with DMAIOMMUTableMappingInvalidationNew
    __EventInvalidateContinue,// ops->Invalidate with DMAIOMMUTableMappingInvalidationContinue
    __EventIsWaiting,         // ops->IsWaiting
    __EventRelease,           // DMAIOMMUPageTableMappingRelease
    __EventFail,              // table->Unit->Fail
    __EventCount
};

// Progress of the fake invalidation record, like a command batch of a queue.
enum __InvalidationState {
    __InvalidationNone,  // Never set up.
    __InvalidationSetUp, // Set up but not sent to the unit.
    __InvalidationSent,  // Sent to the unit and not known to be finished.
    __InvalidationDone   // Sent and finished.
};

struct __Invalidation {
    enum __InvalidationState State;
    unsigned int             Number; // Which set-up this is. Counts from 1.
};

// The n-th call (counted from the last __CheckEvents) of Event returns Status.
// The fake deadline reports "expired" instead. AfterSend tells a stopped
// invalidation whether it was sent before it stopped.
struct __Stop {
    enum __Event Event;
    unsigned int Number;
    oserr_t      Status;
    bool         AfterSend;
};

static DMAIOMMUPageTableConfig_t        g_unit;
static DMAIOMMUPageTable_t              g_table;
static DMAIOMMUMappingConfig_t          g_config;
static DMAIOMMUTableMapping_t           g_mapping;
static struct __Invalidation            g_invalidation;
static int                              g_space;
static const DMAIOMMUTableMappingOps_t* g_ops;

static enum __Event  g_events[__MAX_EVENTS];
static unsigned int  g_eventCount;
static unsigned int  g_eventTotals[__EventCount];
static enum __Event  g_expected[__MAX_EVENTS];
static unsigned int  g_expectedCount;
static struct __Stop g_stop;
static oserr_t       g_lastFailure;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
}

// Writes event into the list and reports whether this call must stop.
static bool
__Record(enum __Event event, oserr_t* statusOut)
{
    assert(g_eventCount < __MAX_EVENTS);
    g_events[g_eventCount++] = event;
    g_eventTotals[event]++;
    if (g_stop.Number != 0 && g_stop.Event == event && g_eventTotals[event] == g_stop.Number) {
        *statusOut = g_stop.Status;
        return true;
    }
    *statusOut = OS_EOK;
    return false;
}

static void
__StopAt(enum __Event event, unsigned int number, oserr_t status, bool afterSend)
{
    g_stop.Event = event;
    g_stop.Number = number;
    g_stop.Status = status;
    g_stop.AfterSend = afterSend;
}

static void
__Want(enum __Event event)
{
    assert(g_expectedCount < __MAX_EVENTS);
    g_expected[g_expectedCount++] = event;
}

// The calls every install and remove make first.
static void
__WantStart(void)
{
    __Want(__EventBegin);
    if (g_ops->WaitReady != NULL) {
        __Want(__EventWaitReady);
    }
}

// Writing leaves checks the deadline first and the unit second, per leaf.
static void
__WantWrites(unsigned int count)
{
    for (unsigned int i = 0; i < count; i++) {
        __Want(__EventDeadline);
        __Want(__EventCheck);
        __Want(__EventWriteLeaf);
    }
}

// Clearing leaves checks the deadline only, per leaf.
static void
__WantClears(unsigned int count)
{
    for (unsigned int i = 0; i < count; i++) {
        __Want(__EventDeadline);
        __Want(__EventClearLeaf);
    }
}

// Compares the calls made with the calls wanted, then starts a new list and
// drops the stop.
static void
__CheckEvents(void)
{
    if (g_eventCount != g_expectedCount ||
        memcmp(g_events, g_expected, g_eventCount * sizeof(enum __Event)) != 0) {
        fprintf(stderr, "events:");
        for (unsigned int i = 0; i < g_eventCount; i++) fprintf(stderr, " %u", (unsigned int)g_events[i]);
        fprintf(stderr, "\nwanted:");
        for (unsigned int i = 0; i < g_expectedCount; i++) fprintf(stderr, " %u", (unsigned int)g_expected[i]);
        fprintf(stderr, "\n");
    }
    assert(g_eventCount == g_expectedCount);
    assert(memcmp(g_events, g_expected, g_eventCount * sizeof(enum __Event)) == 0);
    g_eventCount = 0;
    g_expectedCount = 0;
    memset(g_eventTotals, 0, sizeof(g_eventTotals));
    memset(&g_stop, 0, sizeof(g_stop));
}

oserr_t
DMAIOMMUDeadlineBegin(uint64_t timeoutNs, DMAIOMMUDeadline_t* deadlineOut)
{
    oserr_t status;

    assert(timeoutNs == __TIMEOUT && deadlineOut != NULL);
    if (__Record(__EventBegin, &status)) {
        return status;
    }
    deadlineOut->Start = 0;
    deadlineOut->Budget = timeoutNs;
    return OS_EOK;
}

bool
DMAIOMMUDeadlineExpired(const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    assert(deadline->Budget == __TIMEOUT);
    return __Record(__EventDeadline, &status);
}

oserr_t
DMAIOMMUPageTableWriteLeaves(DMAIOMMUPageTable_t* table, DMAIOMMUPageTableMapping_t* mapping,
                             DMAIOMMUPageTablePoll_t poll, void* pollContext)
{
    oserr_t status;

    assert(table == &g_table && mapping == &g_mapping.Table);
    while (mapping->InstalledBytes < mapping->Config->Length) {
        status = poll(pollContext);
        if (status != OS_EOK) {
            return status;
        }
        if (__Record(__EventWriteLeaf, &status)) {
            return status;
        }
        mapping->InstalledBytes += __PAGE;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableClearLeaves(DMAIOMMUPageTable_t* table, DMAIOMMUPageTableMapping_t* mapping,
                             DMAIOMMUPageTablePoll_t poll, void* pollContext)
{
    oserr_t status;

    assert(table == &g_table && mapping == &g_mapping.Table);
    while (mapping->InstalledBytes > 0) {
        status = poll(pollContext);
        if (status != OS_EOK) {
            return status;
        }
        if (__Record(__EventClearLeaf, &status)) {
            return status;
        }
        mapping->InstalledBytes -= __PAGE;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUPageTableMappingRelease(DMAIOMMUPageTable_t* table, DMAIOMMUPageTableMapping_t* mapping)
{
    oserr_t status;

    assert(table == &g_table && mapping == &g_mapping.Table && mapping->InstalledBytes == 0);
    __Record(__EventRelease, &status);
    return status;
}

static void
__Barrier(void)
{
    oserr_t status;

    __Record(__EventBarrier, &status);
}

static void
__Fail(void* context, oserr_t status)
{
    oserr_t ignored;

    assert(context == &g_unit);
    __Record(__EventFail, &ignored);
    g_lastFailure = status;
}

static oserr_t
__WaitReady(void* space, const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    assert(space == &g_space && deadline->Budget == __TIMEOUT);
    __Record(__EventWaitReady, &status);
    return status;
}

static oserr_t
__Check(void* space)
{
    oserr_t status;

    assert(space == &g_space);
    __Record(__EventCheck, &status);
    return status;
}

// A new invalidation replaces the record. Continue goes on with the one in
// the record, so it must find one that was set up and is not finished.
static oserr_t
__Invalidate(void* space, void* invalidation, enum DMAIOMMUTableMappingInvalidation start,
             const DMAIOMMUDeadline_t* deadline)
{
    struct __Invalidation* record = invalidation;
    oserr_t                status;

    assert(space == &g_space && record == &g_invalidation && deadline->Budget == __TIMEOUT);
    if (start == DMAIOMMUTableMappingInvalidationNew) {
        record->State = __InvalidationSetUp;
        record->Number++;
        if (!__Record(__EventInvalidateNew, &status)) {
            record->State = __InvalidationDone;
            return OS_EOK;
        }
    } else {
        assert(start == DMAIOMMUTableMappingInvalidationContinue);
        assert(record->State == __InvalidationSetUp || record->State == __InvalidationSent);
        if (!__Record(__EventInvalidateContinue, &status)) {
            record->State = __InvalidationDone;
            return OS_EOK;
        }
    }

    if (g_stop.AfterSend) {
        record->State = __InvalidationSent;
    }
    return status;
}

static bool
__IsWaiting(const void* invalidation)
{
    const struct __Invalidation* record = invalidation;
    oserr_t                      status;

    assert(record == &g_invalidation);
    __Record(__EventIsWaiting, &status);
    return record->State == __InvalidationSent;
}

static const DMAIOMMUTableMappingOps_t g_opsWithWait = {
    .WaitReady  = __WaitReady,
    .Check      = __Check,
    .Invalidate = __Invalidate,
    .IsWaiting  = __IsWaiting
};

static const DMAIOMMUTableMappingOps_t g_opsWithoutWait = {
    .WaitReady  = NULL,
    .Check      = __Check,
    .Invalidate = __Invalidate,
    .IsWaiting  = __IsWaiting
};

// Sets up a prepared mapping of __PAGES pages, as a backend has it after
// DMAIOMMUPageTableMappingReserve.
static void
__Begin(void)
{
    memset(&g_unit, 0, sizeof(g_unit));
    memset(&g_table, 0, sizeof(g_table));
    memset(&g_config, 0, sizeof(g_config));
    memset(&g_mapping, 0, sizeof(g_mapping));
    memset(&g_invalidation, 0, sizeof(g_invalidation));
    g_unit.Context = &g_unit;
    g_unit.UnitAddress = 0x9050000;
    g_unit.Barrier = __Barrier;
    g_unit.Fail = __Fail;
    g_table.Unit = &g_unit;
    g_config.DeviceAddress = 0x100000;
    g_config.Length = __PAGES * __PAGE;
    g_mapping.Table.Config = &g_config;
    g_lastFailure = OS_EOK;
    g_eventCount = 0;
    g_expectedCount = 0;
    memset(g_eventTotals, 0, sizeof(g_eventTotals));
    memset(&g_stop, 0, sizeof(g_stop));
}

static oserr_t
__Install(void)
{
    return DMAIOMMUTableMappingInstall(&g_table, &g_mapping, g_ops, &g_space, &g_invalidation, __TIMEOUT);
}

static oserr_t
__Remove(void)
{
    return DMAIOMMUTableMappingRemove(&g_table, &g_mapping, g_ops, &g_space, &g_invalidation, __TIMEOUT);
}

// Installs the mapping with no stop.
static void
__InstallAll(void)
{
    assert(__Install() == OS_EOK);
    __WantStart();
    __WantWrites(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingInstalled);
    assert(g_mapping.Table.InstalledBytes == __PAGES * __PAGE);
    assert(g_invalidation.State == __InvalidationDone && g_invalidation.Number == 1);
}

// A removed mapping stays removed: a second remove calls nothing, not even
// the deadline or WaitReady. Then destroy releases the table pages.
static void
__CheckRemovedAndDestroy(void)
{
    assert(g_mapping.Phase == DMAIOMMUTableMappingRemoved && g_mapping.Table.InstalledBytes == 0);
    assert(g_invalidation.State == __InvalidationDone);
    assert(__Remove() == OS_EOK);
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingRemoved);

    assert(DMAIOMMUTableMappingDestroy(&g_table, &g_mapping) == OS_EOK);
    __Want(__EventRelease);
    __CheckEvents();
}

// Install and remove without a stop, in the order the steps promise.
static void
__TestInstallAndRemove(void)
{
    __Begin();
    __InstallAll();

    // The install invalidation finished, so remove does not wait for it. It
    // clears every leaf and sets up a second invalidation.
    assert(__Remove() == OS_EOK);
    __WantStart();
    __Want(__EventIsWaiting);
    __WantClears(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.Number == 2);
    __CheckRemovedAndDestroy();
}

// A mapping that was never installed has no leaves, but remove still runs
// the barrier and a new invalidation, as both backends did before.
static void
__TestRemovePrepared(void)
{
    __Begin();
    assert(__Remove() == OS_EOK);
    __WantStart();
    __Want(__EventIsWaiting);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.Number == 1);
    __CheckRemovedAndDestroy();
}

// Install only starts from Prepared, and a refused install changes nothing.
static void
__TestInstallWrongPhase(void)
{
    for (enum DMAIOMMUTableMappingPhase phase = DMAIOMMUTableMappingInstalling;
         phase <= DMAIOMMUTableMappingRemoved; phase++) {
        __Begin();
        g_mapping.Phase = phase;
        assert(__Install() == OS_EBUSY);
        __CheckEvents();
        assert(g_mapping.Phase == phase && g_mapping.Table.InstalledBytes == 0);
        assert(g_invalidation.State == __InvalidationNone);
    }
}

// After a failed install: the mapping stays in Installing, install refuses a
// second try, and remove clears what was written. When install left its
// invalidation sent, remove waits for it first.
static void
__RemoveAfterFailedInstall(unsigned int writtenPages)
{
    bool         waiting = g_invalidation.State == __InvalidationSent;
    unsigned int number = g_invalidation.Number;

    assert(g_mapping.Phase == DMAIOMMUTableMappingInstalling);
    assert(g_mapping.Table.InstalledBytes == writtenPages * __PAGE);
    assert(__Install() == OS_EBUSY);
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingInstalling);

    assert(__Remove() == OS_EOK);
    __WantStart();
    __Want(__EventIsWaiting);
    if (waiting) {
        __Want(__EventInvalidateContinue);
    }
    __WantClears(writtenPages);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.Number == number + 1);
    __CheckRemovedAndDestroy();
}

// Stops install at each of its steps, then removes the mapping.
static void
__TestInstallFailures(void)
{
    // The deadline cannot start.
    __Begin();
    __StopAt(__EventBegin, 1, OS_ENOTSUPPORTED, false);
    assert(__Install() == OS_ENOTSUPPORTED);
    __Want(__EventBegin);
    __CheckEvents();
    __RemoveAfterFailedInstall(0);

    // WaitReady times out before any leaf is written.
    if (g_ops->WaitReady != NULL) {
        __Begin();
        __StopAt(__EventWaitReady, 1, OS_ETIMEOUT, false);
        assert(__Install() == OS_ETIMEOUT);
        __WantStart();
        __CheckEvents();
        __RemoveAfterFailedInstall(0);
    }

    // The deadline passes before the second leaf. The unit is not checked
    // once the deadline has passed.
    __Begin();
    __StopAt(__EventDeadline, 2, OS_EOK, false);
    assert(__Install() == OS_ETIMEOUT);
    __WantStart();
    __WantWrites(1);
    __Want(__EventDeadline);
    __CheckEvents();
    __RemoveAfterFailedInstall(1);

    // The unit reports an error before the second leaf.
    __Begin();
    __StopAt(__EventCheck, 2, OS_ECANCELLED, false);
    assert(__Install() == OS_ECANCELLED);
    __WantStart();
    __WantWrites(1);
    __Want(__EventDeadline);
    __Want(__EventCheck);
    __CheckEvents();
    __RemoveAfterFailedInstall(1);

    // The page table builder refuses the third leaf.
    __Begin();
    __StopAt(__EventWriteLeaf, 3, OS_EEXISTS, false);
    assert(__Install() == OS_EEXISTS);
    __WantStart();
    __WantWrites(3);
    __CheckEvents();
    __RemoveAfterFailedInstall(2);

    // The invalidation times out before it was sent. Remove has nothing to
    // wait for.
    __Begin();
    __StopAt(__EventInvalidateNew, 1, OS_ETIMEOUT, false);
    assert(__Install() == OS_ETIMEOUT);
    __WantStart();
    __WantWrites(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.State == __InvalidationSetUp);
    __RemoveAfterFailedInstall(__PAGES);

    // The invalidation times out after it was sent. Remove waits for it.
    __Begin();
    __StopAt(__EventInvalidateNew, 1, OS_ETIMEOUT, true);
    assert(__Install() == OS_ETIMEOUT);
    __WantStart();
    __WantWrites(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.State == __InvalidationSent);
    __RemoveAfterFailedInstall(__PAGES);

    // The unit fails while the invalidation runs.
    __Begin();
    __StopAt(__EventInvalidateNew, 1, OS_ECANCELLED, true);
    assert(__Install() == OS_ECANCELLED);
    __WantStart();
    __WantWrites(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    __RemoveAfterFailedInstall(__PAGES);
}

// A remove that stops before its first step leaves the phase unchanged.
static void
__TestRemoveStopsBeforeSteps(void)
{
    __Begin();
    __InstallAll();
    __StopAt(__EventBegin, 1, OS_ENOTSUPPORTED, false);
    assert(__Remove() == OS_ENOTSUPPORTED);
    __Want(__EventBegin);
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingInstalled);

    if (g_ops->WaitReady != NULL) {
        __StopAt(__EventWaitReady, 1, OS_ETIMEOUT, false);
        assert(__Remove() == OS_ETIMEOUT);
        __WantStart();
        __CheckEvents();
        assert(g_mapping.Phase == DMAIOMMUTableMappingInstalled);
        assert(g_mapping.Table.InstalledBytes == __PAGES * __PAGE);
    }

    assert(__Remove() == OS_EOK);
    __WantStart();
    __Want(__EventIsWaiting);
    __WantClears(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    __CheckRemovedAndDestroy();
}

// Remove stops while it waits for the install invalidation, and the next call
// waits for the same invalidation again before it clears.
static void
__TestRemoveResumeWaitInstall(void)
{
    __Begin();
    __StopAt(__EventInvalidateNew, 1, OS_ETIMEOUT, true);
    assert(__Install() == OS_ETIMEOUT);
    __WantStart();
    __WantWrites(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();

    __StopAt(__EventInvalidateContinue, 1, OS_ETIMEOUT, true);
    assert(__Remove() == OS_ETIMEOUT);
    __WantStart();
    __Want(__EventIsWaiting);
    __Want(__EventInvalidateContinue);
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingWaitInstall);
    assert(g_mapping.Table.InstalledBytes == __PAGES * __PAGE && g_invalidation.Number == 1);

    assert(__Remove() == OS_EOK);
    __WantStart();
    __Want(__EventIsWaiting);
    __Want(__EventInvalidateContinue);
    __WantClears(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.Number == 2);
    __CheckRemovedAndDestroy();
}

// Remove stops part way through the clear, by the deadline or by the page
// table builder. The next call clears the rest and does not ask IsWaiting.
static void
__TestRemoveResumeClear(enum __Event stopEvent, oserr_t stopStatus, oserr_t result)
{
    __Begin();
    __InstallAll();
    __StopAt(stopEvent, 2, stopStatus, false);
    assert(__Remove() == result);
    __WantStart();
    __Want(__EventIsWaiting);
    __WantClears(1);
    __Want(__EventDeadline);
    if (stopEvent == __EventClearLeaf) {
        __Want(__EventClearLeaf);
    }
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingClearLeaves);
    assert(g_mapping.Table.InstalledBytes == (__PAGES - 1) * __PAGE);
    assert(g_invalidation.Number == 1);

    assert(__Remove() == OS_EOK);
    __WantStart();
    __WantClears(__PAGES - 1);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_invalidation.Number == 2);
    __CheckRemovedAndDestroy();
}

// Remove stops in its last invalidation, before or after it was sent. The
// next call goes on with the same invalidation and does not clear again.
static void
__TestRemoveResumeInvalidate(bool afterSend)
{
    __Begin();
    __InstallAll();
    __StopAt(__EventInvalidateNew, 1, OS_ETIMEOUT, afterSend);
    assert(__Remove() == OS_ETIMEOUT);
    __WantStart();
    __Want(__EventIsWaiting);
    __WantClears(__PAGES);
    __Want(__EventBarrier);
    __Want(__EventInvalidateNew);
    __CheckEvents();
    assert(g_mapping.Phase == DMAIOMMUTableMappingInvalidate && g_mapping.Table.InstalledBytes == 0);
    assert(g_invalidation.State == (afterSend ? __InvalidationSent : __InvalidationSetUp));
    assert(g_invalidation.Number == 2);

    assert(__Remove() == OS_EOK);
    __WantStart();
    __Want(__EventInvalidateContinue);
    __CheckEvents();
    assert(g_invalidation.Number == 2);
    __CheckRemovedAndDestroy();
}

// Destroy releases the pages from Prepared and Removed only. In any other
// phase it fails the unit with OS_EBUSY and keeps the pages.
static void
__TestDestroy(void)
{
    for (enum DMAIOMMUTableMappingPhase phase = DMAIOMMUTableMappingPrepared;
         phase <= DMAIOMMUTableMappingRemoved; phase++) {
        __Begin();
        g_mapping.Phase = phase;
        if (phase == DMAIOMMUTableMappingPrepared || phase == DMAIOMMUTableMappingRemoved) {
            assert(DMAIOMMUTableMappingDestroy(&g_table, &g_mapping) == OS_EOK);
            __Want(__EventRelease);
            __CheckEvents();
            assert(g_lastFailure == OS_EOK);
        } else {
            assert(DMAIOMMUTableMappingDestroy(&g_table, &g_mapping) == OS_EBUSY);
            __Want(__EventFail);
            __CheckEvents();
            assert(g_lastFailure == OS_EBUSY);
        }
        assert(g_mapping.Phase == phase);
    }

    // A failed release is passed on. The builder fails the unit itself, so
    // the steps do not fail it a second time.
    __Begin();
    __StopAt(__EventRelease, 1, OS_EUNKNOWN, false);
    assert(DMAIOMMUTableMappingDestroy(&g_table, &g_mapping) == OS_EUNKNOWN);
    __Want(__EventRelease);
    __CheckEvents();
    assert(g_lastFailure == OS_EOK);
}

static void
__RunAll(const char* name, const DMAIOMMUTableMappingOps_t* ops)
{
    g_ops = ops;
    __TestInstallAndRemove();
    __TestRemovePrepared();
    __TestInstallWrongPhase();
    __TestInstallFailures();
    __TestRemoveStopsBeforeSteps();
    __TestRemoveResumeWaitInstall();
    __TestRemoveResumeClear(__EventDeadline, OS_EOK, OS_ETIMEOUT);
    __TestRemoveResumeClear(__EventClearLeaf, OS_EUNKNOWN, OS_EUNKNOWN);
    __TestRemoveResumeInvalidate(false);
    __TestRemoveResumeInvalidate(true);
    __TestDestroy();
    printf("IOMMU mapping steps: %s passed\n", name);
}

int main(void)
{
    // The run with WaitReady goes first. A mutation that calls WaitReady
    // while it is NULL then stops at an assertion of this run, before the run
    // without WaitReady would crash on the NULL call.
    __RunAll("with WaitReady", &g_opsWithWait);
    __RunAll("without WaitReady", &g_opsWithoutWait);
    puts("IOMMU mapping steps: install, remove, resume after a stop and destroy passed");
    return 0;
}
