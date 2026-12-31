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
 * IOMMU Boot Unit List Tests
 * Compiles the production kernel/memory/dma/iommu/boot-units.c and checks
 * how units are added, started, polled and stopped, and what the list answers
 * about a unit. Fake units stand in for the architecture's units, and the
 * fakes of boot_units_fakes.inc stand in for the shared start state,
 * ThreadCreate, and the clock, the sleep and the fault round of the fault loop,
 * so the cases control every input and see every call.
 */

#include <os/osdefs.h>
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

// Keep the kernel log out. Count the lines and keep the last one of each kind.
#define _DEBUG_H_
static unsigned int g_errors;
static unsigned int g_debugLines;
static char         g_lastError[256];
static char         g_lastDebug[256];

static void __Log(unsigned int* counter, char* line, const char* format, ...)
    __attribute__((format(printf, 3, 4)));
static void __Log(unsigned int* counter, char* line, const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    assert(vsnprintf(line, 256, format, arguments) > 0);
    va_end(arguments);
    // Every line must start with the name of the function that logs it.
    assert(strncmp(line, "DMAIOMMUBootUnits", 17) == 0 ||
           strncmp(line, "__StartWaitingUnits:", 20) == 0 ||
           strncmp(line, "__RunWorker:", 12) == 0);
    (*counter)++;
}

#define ERROR(...)   __Log(&g_errors, g_lastError, __VA_ARGS__)
#define WARNING(...) assert(!"the boot unit list logs no warning")
#define DEBUG(...)   __Log(&g_debugLines, g_lastDebug, __VA_ARGS__)
#define TRACE(...)   ((void)0)

#include <dma/iommu/backend.h>
#include "boot_units_fakes.inc"

#ifndef DMA_IOMMU_BOOT_UNITS_SOURCE
#define DMA_IOMMU_BOOT_UNITS_SOURCE "../../kernel/memory/dma/iommu/boot-units.c"
#endif
#include DMA_IOMMU_BOOT_UNITS_SOURCE

// A fake unit of the architecture. Each has its own DMA layer unit, start
// result and poll answer, and counts the calls it gets.
typedef struct __FakeUnit {
    int             Backend;
    oserr_t         StartResult;
    unsigned int    StartCalls;
    oserr_t         PollStatus;
    uint32_t        PollWrites;
    unsigned int    PollCalls;
    uint32_t        PolledCapacity;
    DMAIOMMUFault_t* PolledFaults;
    oserr_t         StopResult;
    unsigned int    StopCalls;
} __FakeUnit_t;

static __FakeUnit_t  g_fakeUnits[DMA_IOMMU_MAX_UNITS + 1];
static __FakeUnit_t* g_startOrder[DMA_IOMMU_MAX_UNITS + 1];
static unsigned int  g_startCount;
static __FakeUnit_t* g_stopOrder[DMA_IOMMU_MAX_UNITS + 1];
static unsigned int  g_stopCount;

static oserr_t
__FakeStart(
    _In_ void* unit)
{
    __FakeUnit_t* fake = unit;

    // Start runs on the iommu thread, and once for each unit.
    assert(g_threadRunning);
    assert(g_startCount <= DMA_IOMMU_MAX_UNITS);
    fake->StartCalls++;
    g_startOrder[g_startCount++] = fake;
    return fake->StartResult;
}

// Writes PollWrites records for hardware ID 0x50, 0x51 and so on.
static oserr_t
__FakePoll(
    _In_  void*                 unit,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    __FakeUnit_t* fake = unit;

    assert(faults != NULL && countOut != NULL && capacity != 0);
    assert(fake->PollWrites <= capacity);
    fake->PollCalls++;
    fake->PolledCapacity = capacity;
    fake->PolledFaults = faults;
    for (uint32_t i = 0; i < fake->PollWrites; i++) {
        faults[i] = (DMAIOMMUFault_t) { .Kind = DMAIOMMUFaultNoMapping, .HardwareID = 0x50 + i };
    }
    *countOut = fake->PollWrites;
    return fake->PollStatus;
}

static struct DMAIOMMUUnit*
__FakeGetBackend(
    _In_ void* unit)
{
    __FakeUnit_t* fake = unit;

    return (struct DMAIOMMUUnit*)&fake->Backend;
}

// Stop runs in the power system call, never on the iommu thread.
static oserr_t
__FakeStop(
    _In_ void* unit)
{
    __FakeUnit_t* fake = unit;

    assert(unit != NULL && !g_threadRunning);
    assert(g_stopCount <= DMA_IOMMU_MAX_UNITS);
    fake->StopCalls++;
    g_stopOrder[g_stopCount++] = fake;
    return fake->StopResult;
}

// The calls of a unit without a Stop call, which most cases use, and of one
// with it.
static const DMAIOMMUBootUnitOps_t g_fakeOps = {
    .Start      = __FakeStart,
    .Poll       = __FakePoll,
    .GetBackend = __FakeGetBackend
};
static const DMAIOMMUBootUnitOps_t g_fakeStopOps = {
    .Start      = __FakeStart,
    .Poll       = __FakePoll,
    .GetBackend = __FakeGetBackend,
    .Stop       = __FakeStop
};

// Empties the list. Every record gets a state outside the enum, so a unit
// that is added without its state set is noticed.
static void
__Reset(void)
{
    memset(g_bootUnits, 0, sizeof(g_bootUnits));
    for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS; i++) {
        atomic_store(&g_bootUnits[i].State, (enum DMAIOMMUBootUnitState)0x5A);
    }
    g_bootUnitCount = 0;
    memset(g_fakeUnits, 0, sizeof(g_fakeUnits));
    memset(g_startOrder, 0, sizeof(g_startOrder));
    g_startCount = 0;
    memset(g_stopOrder, 0, sizeof(g_stopOrder));
    g_stopCount = 0;
    __ResetStartFakes();
    g_errors = 0;
    g_debugLines = 0;
    g_lastError[0] = '\0';
    g_lastDebug[0] = '\0';
}

// Adds count fake units and checks that they get the indexes 0 to count - 1.
static void
__AddUnits(
    _In_ uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint32_t index = UINT32_MAX;

        assert(DMAIOMMUBootUnitsAdd(&g_fakeOps, &g_fakeUnits[i], &index) == OS_EOK);
        assert(index == i);
    }
}

static enum DMAIOMMUBootUnitState
__State(
    _In_ uint32_t index)
{
    enum DMAIOMMUBootUnitState state = (enum DMAIOMMUBootUnitState)0x77;

    assert(DMAIOMMUBootUnitsGetState(index, &state) == OS_EOK);
    return state;
}

static struct DMAIOMMUUnit*
__Backend(
    _In_ uint32_t index)
{
    return (struct DMAIOMMUUnit*)&g_fakeUnits[index].Backend;
}

// Units get the indexes in the order they are added, up to
// DMA_IOMMU_MAX_UNITS. One more is refused and logged, and changes nothing.
static void
TestAddUpToLimit(void)
{
    uint32_t index = 0x1234;

    __Reset();
    __AddUnits(DMA_IOMMU_MAX_UNITS);
    assert(g_bootUnitCount == DMA_IOMMU_MAX_UNITS && g_errors == 0);
    for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS; i++) {
        assert(__State(i) == DMAIOMMUBootUnitWaiting);
        assert(g_bootUnits[i].Unit == &g_fakeUnits[i] && g_bootUnits[i].Ops == &g_fakeOps);
    }

    assert(DMAIOMMUBootUnitsAdd(&g_fakeOps, &g_fakeUnits[DMA_IOMMU_MAX_UNITS], &index) == OS_ENOTSUPPORTED);
    assert(index == 0x1234 && g_bootUnitCount == DMA_IOMMU_MAX_UNITS);
    assert(g_errors == 1 && strstr(g_lastError, "DMAIOMMUBootUnitsAdd: the list already holds 8 units") != NULL);
}

// A missing unit, output or unit call is refused, logged, and adds nothing.
static void
TestAddRefusesMissingArguments(void)
{
    DMAIOMMUBootUnitOps_t noStart = g_fakeOps;
    DMAIOMMUBootUnitOps_t noPoll = g_fakeOps;
    DMAIOMMUBootUnitOps_t noBackend = g_fakeOps;
    uint32_t              index = 0x1234;

    __Reset();
    noStart.Start = NULL;
    noPoll.Poll = NULL;
    noBackend.GetBackend = NULL;
    assert(DMAIOMMUBootUnitsAdd(NULL, &g_fakeUnits[0], &index) == OS_EINVALPARAMS);
    assert(DMAIOMMUBootUnitsAdd(&noStart, &g_fakeUnits[0], &index) == OS_EINVALPARAMS);
    assert(DMAIOMMUBootUnitsAdd(&noPoll, &g_fakeUnits[0], &index) == OS_EINVALPARAMS);
    assert(DMAIOMMUBootUnitsAdd(&noBackend, &g_fakeUnits[0], &index) == OS_EINVALPARAMS);
    assert(DMAIOMMUBootUnitsAdd(&g_fakeOps, NULL, &index) == OS_EINVALPARAMS);
    assert(DMAIOMMUBootUnitsAdd(&g_fakeOps, &g_fakeUnits[0], NULL) == OS_EINVALPARAMS);
    assert(g_errors == 6 && strncmp(g_lastError, "DMAIOMMUBootUnitsAdd:", 21) == 0);
    assert(index == 0x1234 && g_bootUnitCount == 0);
}

// With no unit in the list, start neither begins the start state nor creates
// a thread, so waiters return at once.
static void
TestStartWithoutUnits(void)
{
    __Reset();
    DMAIOMMUBootUnitsStart();
    assert(g_beginCalls == 0 && g_threadCalls == 0 && g_finishCalls == 0);
    assert(g_errors == 0);
}

// The normal path: begin, create the thread, and let the thread start the
// units in index order and finish. Nothing is started before the thread
// runs. The fault worker starts after Finish (checked by the fakes).
static void
TestStartRunsInThread(void)
{
    __Reset();
    __AddUnits(2);
    DMAIOMMUBootUnitsStart();
    assert(g_beginCalls == 1 && g_threadCalls == 1);
    assert(g_startCount == 0 && g_finishCalls == 0);
    assert(__State(0) == DMAIOMMUBootUnitWaiting && __State(1) == DMAIOMMUBootUnitWaiting);

    __RunStartThread();
    assert(g_startCount == 2 && g_startOrder[0] == &g_fakeUnits[0] && g_startOrder[1] == &g_fakeUnits[1]);
    assert(g_finishCalls == 1 && g_workerCalls == 1 && g_errors == 0);
    assert(__State(0) == DMAIOMMUBootUnitStarted && __State(1) == DMAIOMMUBootUnitStarted);

    // One line for each started unit, and one for the fault worker last.
    assert(g_debugLines == 3);
    assert(strcmp(g_lastDebug, "__RunWorker: the IOMMU fault worker polls the started units") == 0);
}

// The started line names the unit by its index.
static void
TestStartedLineNamesTheIndex(void)
{
    __Reset();
    __AddUnits(2);
    g_fakeUnits[0].StartResult = OS_ETIMEOUT;
    g_threadRunning = true;
    __StartWaitingUnits();
    g_threadRunning = false;
    assert(g_debugLines == 1 && strcmp(g_lastDebug, "__StartWaitingUnits: IOMMU unit 1 started") == 0);
}

// A unit that fails to start is recorded and logged with its index and the
// status. The other unit still starts, and the fault worker is needed.
static void
TestStartRecordsFailures(void)
{
    __Reset();
    __AddUnits(2);
    g_fakeUnits[0].StartResult = OS_ETIMEOUT;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_fakeUnits[0].StartCalls == 1 && g_fakeUnits[1].StartCalls == 1);
    assert(__State(0) == DMAIOMMUBootUnitStartFailed && __State(1) == DMAIOMMUBootUnitStarted);
    assert(g_errors == 1);
    assert(strcmp(g_lastError,
                  "__StartWaitingUnits: starting IOMMU unit 0 failed, devices behind it get no DMA: 6") == 0);
    assert(g_finishCalls == 1 && g_workerCalls == 1);
}

// When no unit started, nothing can be polled and no fault worker is started.
// Start still finishes.
static void
TestNoWorkerWithoutStartedUnit(void)
{
    __Reset();
    __AddUnits(2);
    g_fakeUnits[0].StartResult = OS_ETIMEOUT;
    g_fakeUnits[1].StartResult = OS_EUNKNOWN;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(__State(0) == DMAIOMMUBootUnitStartFailed && __State(1) == DMAIOMMUBootUnitStartFailed);
    assert(g_finishCalls == 1 && g_workerCalls == 0 && g_errors == 2);
}

// A unit is started once. A second pass over the list finds nothing to
// start, so a started or failed unit is never started again.
static void
TestStartOnlyWaitingUnits(void)
{
    __Reset();
    __AddUnits(2);
    g_fakeUnits[1].StartResult = OS_ETIMEOUT;
    g_threadRunning = true;
    __StartWaitingUnits();
    __StartWaitingUnits();
    g_threadRunning = false;
    assert(g_fakeUnits[0].StartCalls == 1 && g_fakeUnits[1].StartCalls == 1);
    assert(g_startCount == 2 && g_errors == 1);
}

// If start cannot begin, no thread is created, nothing is finished and the
// units keep waiting.
static void
TestStartWhenBeginFails(void)
{
    __Reset();
    __AddUnits(2);
    g_beginResult = OS_ENOTSUPPORTED;
    DMAIOMMUBootUnitsStart();
    assert(g_beginCalls == 1 && g_threadCalls == 0 && g_finishCalls == 0);
    assert(g_errors == 1 && strstr(g_lastError, "DMAIOMMUBootUnitsStartWorker: unit start could not begin") != NULL);
    assert(g_startCount == 0 && __State(0) == DMAIOMMUBootUnitWaiting);
}

// If the thread cannot be created, start finishes on the boot core, so no
// caller waits for the whole deadline. The units keep waiting.
static void
TestStartWhenThreadFails(void)
{
    __Reset();
    __AddUnits(2);
    g_threadResult = OS_EOOM;
    DMAIOMMUBootUnitsStart();
    assert(g_beginCalls == 1 && g_threadCalls == 1 && g_finishCalls == 1);
    assert(g_errors == 1 && strstr(g_lastError, "iommu thread failed") != NULL);
    assert(g_startCount == 0 && g_workerCalls == 0);
    assert(__State(0) == DMAIOMMUBootUnitWaiting && __State(1) == DMAIOMMUBootUnitWaiting);

    // A failed Finish on that path is logged as well.
    __Reset();
    __AddUnits(2);
    g_threadResult = OS_EOOM;
    g_finishResult = OS_EUNKNOWN;
    DMAIOMMUBootUnitsStart();
    assert(g_finishCalls == 1 && g_errors == 2);
    assert(strstr(g_lastError, "DMAIOMMUBootUnitsStartWorker: recording that unit start finished failed") != NULL);
}

// A failed Finish on the start thread is logged. The units are still started
// and the fault worker still runs.
static void
TestThreadWhenFinishFails(void)
{
    __Reset();
    __AddUnits(2);
    g_finishResult = OS_EUNKNOWN;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_startCount == 2 && g_finishCalls == 1 && g_workerCalls == 1);
    assert(g_errors == 1 && strstr(g_lastError, "__RunWorker: recording that unit start finished failed") != NULL);
    assert(__State(0) == DMAIOMMUBootUnitStarted);
}

// A failed sleep of the fault loop is logged with its status, and the round
// still runs. A sleep that is only woken early is not logged
// (TestStartRunsInThread, which allows no error).
static void
TestFaultLoopWhenSleepFails(void)
{
    __Reset();
    __AddUnits(1);
    g_sleepResults[1] = OS_EINVALPARAMS;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_workerCalls == 1 && g_errors == 1);
    assert(strcmp(g_lastError, "__RunWorker: sleeping between two rounds failed: 4") == 0);
}

// A record past the unit count is never read, even one that looks waiting or
// started.
static void
TestRecordsPastTheCount(void)
{
    struct DMAIOMMUUnit*       unit = NULL;
    enum DMAIOMMUBootUnitState state = DMAIOMMUBootUnitWaiting;

    __Reset();
    __AddUnits(1);
    g_bootUnits[1].Ops = &g_fakeOps;
    g_bootUnits[1].Unit = &g_fakeUnits[1];
    atomic_store(&g_bootUnits[1].State, DMAIOMMUBootUnitStarted);
    assert(DMAIOMMUBootUnitsGetState(1, &state) == OS_ENOENT && state == DMAIOMMUBootUnitWaiting);
    assert(DMAIOMMUBootUnitsGetStartedUnit(1, &unit) == OS_ENOENT && unit == NULL);

    // The started record past the count does not start the fault worker.
    g_fakeUnits[0].StartResult = OS_ETIMEOUT;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_fakeUnits[1].StartCalls == 0 && g_workerCalls == 0);

    // A waiting record past the count is not started, and alone it does not
    // begin start.
    __Reset();
    atomic_store(&g_bootUnits[0].State, DMAIOMMUBootUnitWaiting);
    DMAIOMMUBootUnitsStart();
    assert(g_beginCalls == 0 && g_threadCalls == 0);
}

// The state and the DMA unit that the list reports for each state, for a bad
// index and for a missing output.
static void
TestQueries(void)
{
    struct DMAIOMMUUnit* const untouched = (struct DMAIOMMUUnit*)0x77;
    struct DMAIOMMUUnit*       unit = untouched;
    enum DMAIOMMUBootUnitState state;

    __Reset();
    __AddUnits(3);
    g_fakeUnits[1].StartResult = OS_ETIMEOUT;

    // Before start, every unit waits and none has a started unit.
    assert(__State(0) == DMAIOMMUBootUnitWaiting);
    assert(DMAIOMMUBootUnitsGetStartedUnit(0, &unit) == OS_ENOENT && unit == untouched);

    // Unit 2 keeps waiting, because the start thread only reaches 0 and 1.
    g_threadRunning = true;
    for (uint32_t i = 0; i < 2; i++) {
        oserr_t status = g_bootUnits[i].Ops->Start(g_bootUnits[i].Unit);

        atomic_store(&g_bootUnits[i].State, status == OS_EOK ? DMAIOMMUBootUnitStarted : DMAIOMMUBootUnitStartFailed);
    }
    g_threadRunning = false;

    assert(__State(0) == DMAIOMMUBootUnitStarted);
    assert(__State(1) == DMAIOMMUBootUnitStartFailed);
    assert(__State(2) == DMAIOMMUBootUnitWaiting);
    assert(DMAIOMMUBootUnitsGetStartedUnit(0, &unit) == OS_EOK && unit == __Backend(0));
    unit = untouched;
    assert(DMAIOMMUBootUnitsGetStartedUnit(1, &unit) == OS_ENOENT && unit == untouched);
    assert(DMAIOMMUBootUnitsGetStartedUnit(2, &unit) == OS_ENOENT && unit == untouched);

    // Indexes without a unit.
    state = (enum DMAIOMMUBootUnitState)0x77;
    assert(DMAIOMMUBootUnitsGetState(3, &state) == OS_ENOENT);
    assert(DMAIOMMUBootUnitsGetState(DMA_IOMMU_MAX_UNITS, &state) == OS_ENOENT);
    assert(DMAIOMMUBootUnitsGetState(UINT32_MAX, &state) == OS_ENOENT);
    assert(state == (enum DMAIOMMUBootUnitState)0x77);
    assert(DMAIOMMUBootUnitsGetStartedUnit(3, &unit) == OS_ENOENT);
    assert(DMAIOMMUBootUnitsGetStartedUnit(UINT32_MAX, &unit) == OS_ENOENT && unit == untouched);
    assert(g_errors == 0);

    // A missing output is refused and logged.
    assert(DMAIOMMUBootUnitsGetState(0, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 1 && strncmp(g_lastError, "DMAIOMMUBootUnitsGetState:", 26) == 0);
    assert(DMAIOMMUBootUnitsGetStartedUnit(0, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 2 && strncmp(g_lastError, "DMAIOMMUBootUnitsGetStartedUnit:", 32) == 0);
}

static struct DMAIOMMUUnit* const g_noUnit = (struct DMAIOMMUUnit*)0x77;

// Polls index with a buffer of 4. A status without a unit must leave the unit
// output unchanged, and every other status must set it to the unit's own.
static oserr_t
__Poll(
    _In_  uint32_t         index,
    _Out_ DMAIOMMUFault_t* faults,
    _Out_ uint32_t*        countOut)
{
    struct DMAIOMMUUnit* unit = g_noUnit;
    oserr_t              status;

    *countOut = 99;
    status = DMAIOMMUBootUnitsPoll(index, &unit, faults, 4, countOut);
    if (status == OS_ENOENT || status == OS_EINVALPARAMS) {
        assert(unit == g_noUnit);
    } else {
        assert(unit == __Backend(index));
    }
    return status;
}

static unsigned int
__PollCalls(void)
{
    unsigned int calls = 0;

    for (uint32_t i = 0; i <= DMA_IOMMU_MAX_UNITS; i++) {
        calls += g_fakeUnits[i].PollCalls;
    }
    return calls;
}

// Only a started unit is polled. Every other index answers OS_ENOENT with no
// records, never reaches the unit's Poll call, and logs nothing.
static void
TestPollOnlyStartedUnits(void)
{
    DMAIOMMUFault_t faults[4];
    uint32_t        count;

    // An empty list.
    __Reset();
    assert(__Poll(0, faults, &count) == OS_ENOENT && count == 0);

    // Unit 0 starts and unit 1 fails.
    __Reset();
    __AddUnits(2);
    g_fakeUnits[1].StartResult = OS_ETIMEOUT;

    // Both units still wait.
    assert(__Poll(0, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(1, faults, &count) == OS_ENOENT && count == 0);

    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    g_errors = 0;
    assert(__Poll(1, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(2, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(DMA_IOMMU_MAX_UNITS, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(UINT32_MAX, faults, &count) == OS_ENOENT && count == 0);

    // A record past the unit count is never read, even one that looks started.
    g_bootUnits[2].Ops = &g_fakeOps;
    g_bootUnits[2].Unit = &g_fakeUnits[2];
    atomic_store(&g_bootUnits[2].State, DMAIOMMUBootUnitStarted);
    assert(__Poll(2, faults, &count) == OS_ENOENT && count == 0);
    assert(__PollCalls() == 0 && g_errors == 0);

    // The started unit is polled with the caller's buffer and capacity.
    g_fakeUnits[0].PollWrites = 2;
    assert(__Poll(0, faults, &count) == OS_EOK && count == 2);
    assert(g_fakeUnits[0].PollCalls == 1 && g_fakeUnits[0].PolledCapacity == 4);
    assert(g_fakeUnits[0].PolledFaults == faults);
    assert(faults[0].HardwareID == 0x50 && faults[1].HardwareID == 0x51);

    // Every status of the Poll call is passed on, and records written with a
    // failure stay valid.
    g_fakeUnits[0].PollWrites = 1;
    g_fakeUnits[0].PollStatus = OS_ECANCELLED;
    assert(__Poll(0, faults, &count) == OS_ECANCELLED && count == 1);
    g_fakeUnits[0].PollWrites = 0;
    g_fakeUnits[0].PollStatus = OS_EBUSY;
    assert(__Poll(0, faults, &count) == OS_EBUSY && count == 0);
    assert(__PollCalls() == 3 && g_errors == 0);
}

// Missing outputs and a zero capacity are refused and logged before the
// index is looked at, so nothing is written and no unit is polled.
static void
TestPollRefusesBadArguments(void)
{
    // First at an index without a unit, then at the started unit.
    const uint32_t       indexes[2] = { 1, 0 };
    DMAIOMMUFault_t      faults[4];
    struct DMAIOMMUUnit* unit = NULL;
    uint32_t             count = 99;

    __Reset();
    __AddUnits(1);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();

    for (uint32_t i = 0; i < 2; i++) {
        uint32_t     index = indexes[i];
        unsigned int errors = g_errors;

        assert(DMAIOMMUBootUnitsPoll(index, NULL, faults, 4, &count) == OS_EINVALPARAMS);
        assert(DMAIOMMUBootUnitsPoll(index, &unit, NULL, 4, &count) == OS_EINVALPARAMS);
        assert(DMAIOMMUBootUnitsPoll(index, &unit, faults, 0, &count) == OS_EINVALPARAMS);
        assert(DMAIOMMUBootUnitsPoll(index, &unit, faults, 4, NULL) == OS_EINVALPARAMS);
        assert(g_errors == errors + 4 && strncmp(g_lastError, "DMAIOMMUBootUnitsPoll:", 22) == 0);
    }
    assert(unit == NULL && count == 99 && __PollCalls() == 0);
}

// Adds one unit with the given calls and puts it in state.
static void
__AddUnitIn(
    _In_ const DMAIOMMUBootUnitOps_t* ops,
    _In_ enum DMAIOMMUBootUnitState   state)
{
    uint32_t index = UINT32_MAX;

    assert(DMAIOMMUBootUnitsAdd(ops, &g_fakeUnits[g_bootUnitCount], &index) == OS_EOK);
    atomic_store(&g_bootUnits[index].State, state);
}

// Every unit with a Stop call is stopped once, in index order, whatever its
// state. A unit without one is skipped. The states do not change, and nothing
// is logged, begun or slept.
static void
TestStopEveryState(void)
{
    // An empty list. A record past the unit count is never stopped, even one
    // that looks started.
    __Reset();
    g_bootUnits[0].Ops = &g_fakeStopOps;
    g_bootUnits[0].Unit = &g_fakeUnits[0];
    atomic_store(&g_bootUnits[0].State, DMAIOMMUBootUnitStarted);
    DMAIOMMUBootUnitsStop();
    assert(g_stopCount == 0 && g_errors == 0);

    __AddUnitIn(&g_fakeStopOps, DMAIOMMUBootUnitWaiting);
    __AddUnitIn(&g_fakeOps, DMAIOMMUBootUnitStarted);
    __AddUnitIn(&g_fakeStopOps, DMAIOMMUBootUnitStarted);
    __AddUnitIn(&g_fakeStopOps, DMAIOMMUBootUnitStartFailed);

    DMAIOMMUBootUnitsStop();
    assert(g_stopCount == 3);
    assert(g_stopOrder[0] == &g_fakeUnits[0]);
    assert(g_stopOrder[1] == &g_fakeUnits[2]);
    assert(g_stopOrder[2] == &g_fakeUnits[3]);
    assert(__State(0) == DMAIOMMUBootUnitWaiting && __State(1) == DMAIOMMUBootUnitStarted);
    assert(__State(2) == DMAIOMMUBootUnitStarted && __State(3) == DMAIOMMUBootUnitStartFailed);
    assert(g_errors == 0 && g_debugLines == 0);
    assert(g_beginCalls == 0 && g_threadCalls == 0 && g_sleepCalls == 0);
}

// A failed Stop is logged with the index of the unit and the status, and the
// units after it are still stopped.
static void
TestStopGoesOnAfterFailure(void)
{
    __Reset();
    __AddUnitIn(&g_fakeStopOps, DMAIOMMUBootUnitStarted);
    __AddUnitIn(&g_fakeStopOps, DMAIOMMUBootUnitStarted);
    __AddUnitIn(&g_fakeStopOps, DMAIOMMUBootUnitStarted);
    g_fakeUnits[1].StopResult = OS_ETIMEOUT;

    DMAIOMMUBootUnitsStop();
    assert(g_stopCount == 3);
    assert(g_fakeUnits[0].StopCalls == 1 && g_fakeUnits[1].StopCalls == 1 && g_fakeUnits[2].StopCalls == 1);
    assert(g_errors == 1);
    assert(strcmp(g_lastError, "DMAIOMMUBootUnitsStop: stopping IOMMU unit 1 failed: 6") == 0);
}

static bool
__FakeUsesInterrupts(
    _In_ void* unit)
{
    (void)unit;
    return true;
}

static bool
__FakeUsesPolling(
    _In_ void* unit)
{
    (void)unit;
    return false;
}

static const DMAIOMMUBootUnitOps_t g_fakeIrqOps = {
    .Start = __FakeStart,
    .Poll = __FakePoll,
    .GetBackend = __FakeGetBackend,
    .UsesInterrupts = __FakeUsesInterrupts
};

static const DMAIOMMUBootUnitOps_t g_fakePolledOps = {
    .Start = __FakeStart,
    .Poll = __FakePoll,
    .GetBackend = __FakeGetBackend,
    .UsesInterrupts = __FakeUsesPolling
};

// When all started units use interrupts, the worker waits without a deadline.
static void
TestIrqDrivenWorker(void)
{
    uint32_t index = UINT32_MAX;

    __Reset();
    assert(DMAIOMMUBootUnitsAdd(&g_fakeIrqOps, &g_fakeUnits[0], &index) == OS_EOK && index == 0);
    g_futexExpectIrqMode = true;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_workerCalls == 1 && g_errors == 0 && g_futexWaitCalls == 1);
    assert(strcmp(g_lastDebug,
                  "__RunWorker: the IOMMU fault worker waits for fault interrupts from the started units") == 0);
}

// Mixed mode (one IRQ unit and one polled unit) keeps the timed poll loop.
static void
TestMixedIrqAndPolledWorker(void)
{
    uint32_t index = UINT32_MAX;

    __Reset();
    assert(DMAIOMMUBootUnitsAdd(&g_fakeIrqOps, &g_fakeUnits[0], &index) == OS_EOK && index == 0);
    assert(DMAIOMMUBootUnitsAdd(&g_fakePolledOps, &g_fakeUnits[1], &index) == OS_EOK && index == 1);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_workerCalls == 1 && g_errors == 0 && g_futexWaitCalls == 2);
    assert(strcmp(g_lastDebug,
                  "__RunWorker: the IOMMU fault worker polls the started units") == 0);
}

// A fault notification arriving before FutexWait sets pending and avoids blocking.
static void
TestNotifyBeforeWait(void)
{
    uint32_t index = UINT32_MAX;

    __Reset();
    assert(DMAIOMMUBootUnitsAdd(&g_fakeIrqOps, &g_fakeUnits[0], &index) == OS_EOK && index == 0);
    g_futexExpectIrqMode = true;
    DMAIOMMUBootUnitsNotifyFault(0);
    assert(g_futexWakeCalls == 1);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_workerCalls == 1 && g_errors == 0 && g_futexWaitCalls == 1);
}

int
main(void)
{
    TestAddUpToLimit();
    TestAddRefusesMissingArguments();
    TestStartWithoutUnits();
    TestStartRunsInThread();
    TestStartedLineNamesTheIndex();
    TestStartRecordsFailures();
    TestNoWorkerWithoutStartedUnit();
    TestStartOnlyWaitingUnits();
    TestStartWhenBeginFails();
    TestStartWhenThreadFails();
    TestThreadWhenFinishFails();
    TestFaultLoopWhenSleepFails();
    TestIrqDrivenWorker();
    TestMixedIrqAndPolledWorker();
    TestNotifyBeforeWait();
    TestRecordsPastTheCount();
    TestQueries();
    TestPollOnlyStartedUnits();
    TestPollRefusesBadArguments();
    TestStopEveryState();
    TestStopGoesOnAfterFailure();
    printf("IOMMU boot unit list tests passed\n");
    return 0;
}
