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
 */

// Fakes for what the shared boot unit list (kernel/memory/dma/iommu/
// boot-units.c) calls when it starts units: the shared start state,
// ThreadCreate, and the monotonic clock, SchedulerSleep and the fault round
// that the fault loop of the iommu thread uses. Included by the shared list
// test and by the Arm SMMU units test, before the production sources. The
// fake thread is not run at once. A case calls __RunStartThread when it wants
// the iommu thread to run.
//
// The fakes check the order of the start. Begin comes before the thread is
// created. On the thread, Finish comes after every unit record is written,
// and the fault loop runs after Finish and only when a unit started. The
// loop sleeps one poll period before each fault round. It never ends, so
// the fakes let it run __FAULT_LOOP_ROUNDS rounds and then jump back out to
// __RunStartThread from the last round.

#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <string.h>

// Keep the threading header out and give the list the three names it uses.
#define __THREADING_H__
typedef void (*ThreadEntry_t)(void*);
#define THREADING_KERNELMODE 0x00000000U
oserr_t ThreadCreate(const char* name, ThreadEntry_t entry, void* arguments, unsigned int flags,
                     uuid_t memorySpaceHandle, size_t kernelMaxStackSize, size_t userMaxStackSize,
                     uuid_t* handle);

#include <dma/iommu/boot-units.h>
#include <futex.h>
#include <stdatomic.h>
#include "../../kernel/memory/dma/iommu/start.h"

static int           g_beginCalls;
static oserr_t       g_beginResult;
static int           g_finishCalls;
static oserr_t       g_finishResult;
static int           g_workerCalls;
static int           g_threadCalls;
static oserr_t       g_threadResult;
static ThreadEntry_t g_threadEntry;
static bool          g_threadRunning;

// The fault loop. g_workerCalls counts the runs of the thread that entered
// the loop and reached its last round. g_sleepCalls and g_faultRounds count
// the sleeps and rounds of the current run. g_sleepResults holds what each
// sleep of a run returns.
#define __FAULT_LOOP_ROUNDS 2U
static unsigned int  g_sleepCalls;
static unsigned int  g_faultRounds;
static oserr_t       g_sleepResults[__FAULT_LOOP_ROUNDS];
static jmp_buf       g_threadExit;

// Tells whether a unit in the list is in state. Reads the list through its
// public call, so the check does not depend on how the list keeps its records.
static bool
__FakeAnyUnitIn(
    _In_ enum DMAIOMMUBootUnitState state)
{
    enum DMAIOMMUBootUnitState unitState;

    for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS; i++) {
        if (DMAIOMMUBootUnitsGetState(i, &unitState) == OS_EOK && unitState == state) {
            return true;
        }
    }
    return false;
}

oserr_t
DMAIOMMUStartBegin(void)
{
    // Start must begin before the thread that finishes it exists.
    assert(g_threadCalls == 0);
    g_beginCalls++;
    return g_beginResult;
}

oserr_t
DMAIOMMUStartFinish(void)
{
    // On the start thread, Finish comes after every waiting unit was handled.
    if (g_threadRunning) {
        assert(!__FakeAnyUnitIn(DMAIOMMUBootUnitWaiting));
    }
    g_finishCalls++;
    return g_finishResult;
}

// The monotonic time is fixed, so the sleep can check its deadline. The
// nanoseconds are close to a full second, so the deadline has to carry into
// the seconds.
void
SystemTimerGetMonotonicTime(
    _Out_ OSTimestamp_t* time)
{
    time->Seconds = 10;
    time->Nanoseconds = 950000000;
}

static bool          g_futexWakePending;
static bool          g_futexNotifyBeforeWait;
static bool          g_futexExpectIrqMode;
static bool          g_futexFallbackSleep;

oserr_t
SchedulerSleep(
    _In_ OSTimestamp_t* deadline)
{
    // Only the fault loop sleeps, after Finish. In the fallback path after a
    // FutexWait error, the round counter matches g_sleepCalls - 1 because
    // FutexWait already consumed the round's slot.
    assert(g_threadRunning && g_finishCalls == 1);
    assert(deadline != NULL && deadline->Seconds == 11 && deadline->Nanoseconds == 50000000);
    if (g_futexFallbackSleep) {
        g_futexFallbackSleep = false;
        assert(g_sleepCalls == g_faultRounds + 1);
        return OS_EOK;
    }
    assert(g_sleepCalls == g_faultRounds);
    assert(g_sleepCalls < __FAULT_LOOP_ROUNDS);

    // The loop must run a round after every sleep, whatever it returned.
    return g_sleepResults[g_sleepCalls++];
}

static int           g_futexWakeCalls;
static int           g_futexWaitCalls;
static bool          g_futexNotifyBeforeWait;
static bool          g_futexExpectIrqMode;

oserr_t
FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    assert(futex != NULL && count == 1 && flags == 0);
    g_futexWakeCalls++;
    return OS_ENOENT;
}

oserr_t
FutexWait(
    _In_ OSAsyncContext_t* asyncContext,
    _In_ _Atomic(int)*     futex,
    _In_ int               expectedValue,
    _In_ int               flags,
    _In_ _Atomic(int)*     futex2,
    _In_ int               count,
    _In_ int               operation,
    _In_ OSTimestamp_t*    deadline)
{
    assert(asyncContext == NULL && futex != NULL && flags == 0);
    assert(futex2 == NULL && count == 0 && operation == 0);
    assert(g_threadRunning && g_finishCalls == 1);
    g_futexWaitCalls++;

    if (atomic_load(futex) != expectedValue) {
        return OS_EINTERRUPTED;
    }

    if (deadline == NULL) {
        oserr_t result;

        assert(g_futexExpectIrqMode);
        if (g_futexNotifyBeforeWait) {
            g_futexNotifyBeforeWait = false;
            DMAIOMMUBootUnitsNotifyFault(0);
            return OS_EOK;
        }
        assert(g_sleepCalls < __FAULT_LOOP_ROUNDS);
        result = g_sleepResults[g_sleepCalls++];
        if (result != OS_EOK && result != OS_EINTERRUPTED) {
            g_futexFallbackSleep = true;
        }
        return result;
    }

    assert(!g_futexExpectIrqMode);
    assert(g_sleepCalls == g_faultRounds);
    assert(deadline->Seconds == 11 && deadline->Nanoseconds == 50000000);
    assert(g_sleepCalls < __FAULT_LOOP_ROUNDS);
    {
        oserr_t result = g_sleepResults[g_sleepCalls++];

        if (result != OS_EOK && result != OS_ETIMEOUT && result != OS_EINTERRUPTED) {
            g_futexFallbackSleep = true;
        }
        return result;
    }
}

void
DMAIOMMUProcessFaults(void)
{
    // A round runs on the thread after Finish, only when a unit started.
    assert(g_threadRunning && g_finishCalls == 1);
    assert(__FakeAnyUnitIn(DMAIOMMUBootUnitStarted));
    if (!g_futexExpectIrqMode) {
        assert(g_sleepCalls == g_faultRounds + 1);
    }
    g_faultRounds++;
    if (g_faultRounds == __FAULT_LOOP_ROUNDS) {
        longjmp(g_threadExit, 1);
    }
}

void
DMAIOMMUBootUnitsStart(void)
{
    DMAIOMMUBootUnitsStartWorker(DMAIOMMUProcessFaults);
}

oserr_t
ThreadCreate(
    _In_ const char*   name,
    _In_ ThreadEntry_t entry,
    _In_ void*         arguments,
    _In_ unsigned int  flags,
    _In_ uuid_t        memorySpaceHandle,
    _In_ size_t        kernelMaxStackSize,
    _In_ size_t        userMaxStackSize,
    _In_ uuid_t*       handle)
{
    assert(strcmp(name, "iommu") == 0);
    assert(entry != NULL && arguments == NULL && handle != NULL);
    assert(flags == THREADING_KERNELMODE && memorySpaceHandle == UUID_INVALID);
    assert(kernelMaxStackSize == 0 && userMaxStackSize == 0);
    assert(g_beginCalls == 1);
    g_threadCalls++;
    if (g_threadResult != OS_EOK) {
        return g_threadResult;
    }
    g_threadEntry = entry;
    *handle = 42;
    return OS_EOK;
}

// Runs the captured iommu thread. The thread either ends by itself, which
// it may only do when no unit started, or it enters the fault loop and the
// last fake round jumps back here.
static void
__RunStartThread(void)
{
    assert(g_threadEntry != NULL);
    g_threadRunning = true;
    g_sleepCalls = 0;
    g_faultRounds = 0;
    if (setjmp(g_threadExit) == 0) {
        g_threadEntry(NULL);
        assert(!__FakeAnyUnitIn(DMAIOMMUBootUnitStarted));
        assert(g_sleepCalls == 0 && g_faultRounds == 0);
    } else {
        unsigned int expectedSleeps = g_futexExpectIrqMode ? (__FAULT_LOOP_ROUNDS - 1U) : __FAULT_LOOP_ROUNDS;

        assert(g_sleepCalls == expectedSleeps && g_faultRounds == __FAULT_LOOP_ROUNDS);
        g_workerCalls++;
    }
    g_threadRunning = false;
}

// Puts every fake back to its first state. Each fake call then succeeds. The
// first sleep is woken early and the next one lasts until its deadline.
static void
__ResetStartFakes(void)
{
    g_beginCalls = 0;
    g_beginResult = OS_EOK;
    g_finishCalls = 0;
    g_finishResult = OS_EOK;
    g_workerCalls = 0;
    g_threadCalls = 0;
    g_threadResult = OS_EOK;
    g_threadEntry = NULL;
    g_threadRunning = false;
    g_sleepCalls = 0;
    g_faultRounds = 0;
    g_futexWakeCalls = 0;
    g_futexWaitCalls = 0;
    g_futexNotifyBeforeWait = false;
    g_futexExpectIrqMode = false;
    g_futexFallbackSleep = false;
    g_sleepResults[0] = OS_EINTERRUPTED;
    g_sleepResults[1] = OS_EOK;
}
