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

// Compiles the production kernel/memory/dma/iommu-start.c with host fakes for
// the system clocks and the two futex calls. Most cases run on one thread: the
// fake FutexWait runs one scripted step per call, so each pass of the wait
// loop can be checked on its own. The last case blocks real threads in the
// fake futex to check that one finish wakes every waiter.
#include <os/osdefs.h>
#include <os/types/async.h>
#include <os/types/time.h>
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// Keep the kernel headers out. The fakes below declare what the production
// file uses from them.
#define __COMPONENT_TIMER__
#define __FUTEX_H__
#define _DEBUG_H_
typedef clock_t tick_t;

static unsigned int g_errors;
static char         g_lastError[256];

static void __Error(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void __Error(const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    assert(vsnprintf(g_lastError, sizeof(g_lastError), format, arguments) > 0);
    va_end(arguments);
    // Error lines must start with the function name.
    assert(strncmp(g_lastError, "DMAIOMMUStart", 13) == 0);
    g_errors++;
}

#define ERROR(...)   __Error(__VA_ARGS__)
#define WARNING(...) ((void)0)
#define TRACE(...)   ((void)0)

void    SystemTimerGetClockFrequency(UInteger64_t* frequencyOut);
void    SystemTimerGetTimestamp(tick_t* timestampOut);
void    SystemTimerGetWallClockTime(OSTimestamp_t* timeOut);
oserr_t FutexWait(OSAsyncContext_t* asyncContext, _Atomic(int)* futex, int expectedValue, int flags,
                  _Atomic(int)* futex2, int count, int operation, OSTimestamp_t* deadline);
oserr_t FutexWake(_Atomic(int)* futex, int count, int flags);

#ifndef DMA_IOMMU_START_SOURCE
#define DMA_IOMMU_START_SOURCE "../kernel/memory/dma/iommu-start.c"
#endif
#include DMA_IOMMU_START_SOURCE

#define SECONDS(count) ((int64_t)(count) * NSEC_PER_SEC)

// Fake clocks, in nanoseconds. The monotonic clock starts away from zero so a
// start time of zero is never mistaken for a valid one.
static uint64_t         g_frequency;
static _Atomic(int64_t) g_monotonicNs;
static _Atomic(int64_t) g_wallNs;

void
SystemTimerGetClockFrequency(
    _Out_ UInteger64_t* frequencyOut)
{
    frequencyOut->QuadPart = g_frequency;
}

void
SystemTimerGetTimestamp(
    _Out_ tick_t* timestampOut)
{
    *timestampOut = (tick_t)atomic_load(&g_monotonicNs);
}

// The production file never reads the wall clock. It is provided so that a
// mutant that builds its deadline on the wall clock still links, and fails.
void
SystemTimerGetWallClockTime(
    _Out_ OSTimestamp_t* timeOut)
{
    int64_t wall = atomic_load(&g_wallNs);

    timeOut->Seconds = wall / NSEC_PER_SEC;
    timeOut->Nanoseconds = wall % NSEC_PER_SEC;
}

static void
__Advance(
    _In_ int64_t nanoseconds)
{
    atomic_fetch_add(&g_monotonicNs, nanoseconds);
    atomic_fetch_add(&g_wallNs, nanoseconds);
}

// One scripted step runs inside one FutexWait call, after the value check.
typedef oserr_t (*__FutexStep_t)(void);

#define MAX_STEPS 4

static __FutexStep_t g_steps[MAX_STEPS];
static int           g_stepCount;
static int           g_waitCalls;
static int64_t       g_deadlines[MAX_STEPS];
static int           g_wakeCalls;
static oserr_t       g_wakeResult;

// The threaded case blocks real threads. A wake hands out tokens, and each
// blocked thread takes one token before it returns.
static bool            g_threaded;
static pthread_mutex_t g_futexLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_futexCondition = PTHREAD_COND_INITIALIZER;
static int             g_blocked;
static int             g_wakeTokens;

static oserr_t
__ThreadedWait(
    _In_ _Atomic(int)* futex,
    _In_ int           expectedValue)
{
    assert(pthread_mutex_lock(&g_futexLock) == 0);
    if (atomic_load(futex) != expectedValue) {
        assert(pthread_mutex_unlock(&g_futexLock) == 0);
        return OS_EINTERRUPTED;
    }

    g_blocked++;
    while (g_wakeTokens == 0) {
        assert(pthread_cond_wait(&g_futexCondition, &g_futexLock) == 0);
    }
    g_wakeTokens--;
    g_blocked--;
    assert(pthread_mutex_unlock(&g_futexLock) == 0);
    return OS_EOK;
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
    assert(asyncContext == NULL && futex2 == NULL && count == 0 && operation == 0);
    assert(futex == &g_startState && expectedValue == __IOMMU_START_RUNNING);
    // The waker runs in another memory space, so the futex must be shared.
    assert(flags == 0);
    assert(deadline != NULL);

    if (g_threaded) {
        return __ThreadedWait(futex, expectedValue);
    }

    assert(g_waitCalls < g_stepCount);
    g_deadlines[g_waitCalls] = deadline->Seconds * NSEC_PER_SEC + deadline->Nanoseconds;
    if (atomic_load(futex) != expectedValue) {
        g_waitCalls++;
        return OS_EINTERRUPTED;
    }
    return g_steps[g_waitCalls++]();
}

oserr_t
FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    int available;
    int woken;

    assert(futex == &g_startState);
    assert(count == INT_MAX);
    assert(flags == 0);
    g_wakeCalls++;

    if (!g_threaded) {
        return g_wakeResult;
    }

    assert(pthread_mutex_lock(&g_futexLock) == 0);
    available = g_blocked - g_wakeTokens;
    woken = count < available ? count : available;
    g_wakeTokens += woken;
    assert(pthread_cond_broadcast(&g_futexCondition) == 0);
    assert(pthread_mutex_unlock(&g_futexLock) == 0);
    return woken != 0 ? OS_EOK : OS_ENOENT;
}

// Scripted steps.

// Another thread finishes start and wakes this waiter.
static oserr_t
__StepWake(void)
{
    assert(DMAIOMMUStartFinish() == OS_EOK);
    return OS_EOK;
}

// Another thread finishes start after this waiter checked the value, so the
// futex reports that the value changed.
static oserr_t
__StepFinishBeforeSleep(void)
{
    assert(DMAIOMMUStartFinish() == OS_EOK);
    return OS_EINTERRUPTED;
}

// The sleep runs until the monotonic deadline that was passed in.
static oserr_t
__StepSleepUntilDeadline(void)
{
    int64_t deadline = g_deadlines[g_waitCalls - 1];

    __Advance(deadline - atomic_load(&g_monotonicNs));
    return OS_ETIMEOUT;
}

// The boot-time clock sync moves the wall clock to the real date one second
// into the sleep. The deadline is a monotonic time, so the sleep goes on.
// Here the waiter is woken by something else just after the jump.
static oserr_t
__StepWallClockJump(void)
{
    __Advance(SECONDS(1));
    atomic_fetch_add(&g_wallNs, SECONDS(26LL * 365 * 24 * 60 * 60));
    return OS_EOK;
}

// The sleep ends two seconds in, with start still running.
static oserr_t
__StepEarlyWake(void)
{
    __Advance(SECONDS(2));
    return OS_EOK;
}

static oserr_t
__StepOutOfMemory(void)
{
    return OS_EOOM;
}

static void
__Reset(void)
{
    atomic_store(&g_startState, __IOMMU_START_NOTHING);
    g_startTimestamp = 0;
    g_frequency = NSEC_PER_SEC;
    atomic_store(&g_monotonicNs, SECONDS(100));
    atomic_store(&g_wallNs, SECONDS(5));
    memset(g_steps, 0, sizeof(g_steps));
    memset(g_deadlines, 0, sizeof(g_deadlines));
    g_stepCount = 0;
    g_waitCalls = 0;
    g_wakeCalls = 0;
    g_wakeResult = OS_ENOENT;
    g_errors = 0;
    g_threaded = false;
    g_blocked = 0;
    g_wakeTokens = 0;
}

static void
__Script(
    _In_ int           count,
    _In_ __FutexStep_t first,
    _In_ __FutexStep_t second)
{
    assert(count >= 1 && count <= 2);
    g_steps[0] = first;
    g_steps[1] = second;
    g_stepCount = count;
}

// A build that never began unit start must never sleep.
static void
TestNothingToStart(void)
{
    __Reset();
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 0 && g_errors == 0);
}

static void
TestBeginAndFinishRules(void)
{
    // Without a running clock, Begin refuses and nothing waits.
    __Reset();
    g_frequency = 0;
    assert(DMAIOMMUStartBegin() == OS_ENOTSUPPORTED);
    assert(g_errors == 1);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 0);

    // A second Begin is refused and keeps the first start time.
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);
    __Advance(SECONDS(3));
    assert(DMAIOMMUStartBegin() == OS_EBUSY);
    assert(g_errors == 1);
    assert(g_startTimestamp == (uint64_t)SECONDS(100));

    // Finish without Begin is refused and wakes nobody.
    __Reset();
    assert(DMAIOMMUStartFinish() == OS_EBUSY);
    assert(g_errors == 1 && g_wakeCalls == 0);
    assert(DMAIOMMUStartWait() == OS_EOK);

    // A second Finish is refused as well.
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);
    assert(DMAIOMMUStartFinish() == OS_EOK);
    assert(DMAIOMMUStartFinish() == OS_EBUSY);
    assert(g_wakeCalls == 1 && g_errors == 1);
}

// Finish with nobody waiting is normal, and later waits return at once.
static void
TestFinishedBeforeWait(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);
    assert(DMAIOMMUStartFinish() == OS_EOK);
    assert(g_wakeCalls == 1 && g_errors == 0);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 0);
}

// A waiter that arrives 7 seconds in sleeps for the 3 seconds that are left
// of the shared deadline, not for a full 10 seconds.
static void
TestWokenWithSharedDeadline(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);
    __Advance(SECONDS(7));

    __Script(1, __StepWake, NULL);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 1);
    assert(g_deadlines[0] == atomic_load(&g_monotonicNs) + SECONDS(3));
    assert(g_errors == 0);
}

// A start that never finishes ends every wait at the shared deadline. Later
// callers do not wait again. A late Finish still counts.
static void
TestTimeoutAndLateFinish(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);
    __Advance(SECONDS(4));

    __Script(1, __StepSleepUntilDeadline, NULL);
    assert(DMAIOMMUStartWait() == OS_ETIMEOUT);
    assert(g_waitCalls == 1);
    assert(atomic_load(&g_monotonicNs) == SECONDS(110));

    // Exactly at the deadline, a second caller returns without sleeping.
    assert(DMAIOMMUStartWait() == OS_ETIMEOUT);
    assert(g_waitCalls == 1);

    assert(DMAIOMMUStartFinish() == OS_EOK);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 1 && g_errors == 0);
}

// The wall clock jumps forward 26 years during the first sleep. Both sleeps
// end at the same monotonic deadline, 10 seconds after start began.
static void
TestWallClockJump(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);

    __Script(2, __StepWallClockJump, __StepWake);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 2);
    assert(g_deadlines[0] == SECONDS(110));
    assert(g_deadlines[1] == SECONDS(110));
    assert(g_errors == 0);
}

// A sleep that ends with start still running goes back to sleep for the rest.
static void
TestEarlyWake(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);

    __Script(2, __StepEarlyWake, __StepWake);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 2);
    assert(g_deadlines[1] == SECONDS(110));
}

// Start finishes after the waiter read RUNNING but before it could sleep.
static void
TestFinishBeforeSleep(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);

    __Script(1, __StepFinishBeforeSleep, NULL);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 1 && g_errors == 0);
}

// A futex failure is logged and returned instead of retried.
static void
TestWaitError(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);

    __Script(1, __StepOutOfMemory, NULL);
    assert(DMAIOMMUStartWait() == OS_EOOM);
    assert(g_waitCalls == 1 && g_errors == 1);
    assert(strstr(g_lastError, "DMAIOMMUStartWait") != NULL);
}

// A failed wake is reported, but start still counts as finished.
static void
TestWakeError(void)
{
    __Reset();
    assert(DMAIOMMUStartBegin() == OS_EOK);
    g_wakeResult = OS_EUNKNOWN;
    assert(DMAIOMMUStartFinish() == OS_EUNKNOWN);
    assert(g_errors == 1);
    assert(DMAIOMMUStartWait() == OS_EOK);
    assert(g_waitCalls == 0);
}

#define WAITER_COUNT 4

static _Atomic(int) g_waitersDone;
static oserr_t      g_waiterResults[WAITER_COUNT];

static void*
__Waiter(
    _In_ void* argument)
{
    int index = (int)(intptr_t)argument;

    g_waiterResults[index] = DMAIOMMUStartWait();
    atomic_fetch_add(&g_waitersDone, 1);
    return NULL;
}

// Polls a condition for up to five seconds of real time, so a waiter that is
// never woken fails an assertion instead of hanging the test.
static bool
__WaitFor(
    _In_ bool (*condition)(void))
{
    struct timespec pause = { 0, 1000000 };

    for (int i = 0; i < 5000; i++) {
        if (condition()) {
            return true;
        }
        nanosleep(&pause, NULL);
    }
    return false;
}

static bool
__AllBlocked(void)
{
    int blocked;

    assert(pthread_mutex_lock(&g_futexLock) == 0);
    blocked = g_blocked;
    assert(pthread_mutex_unlock(&g_futexLock) == 0);
    return blocked == WAITER_COUNT;
}

static bool
__AllDone(void)
{
    return atomic_load(&g_waitersDone) == WAITER_COUNT;
}

// One Finish wakes every thread that sleeps in the wait.
static void
TestOneFinishWakesEveryWaiter(void)
{
    pthread_t threads[WAITER_COUNT];

    __Reset();
    g_threaded = true;
    atomic_store(&g_waitersDone, 0);
    assert(DMAIOMMUStartBegin() == OS_EOK);

    for (int i = 0; i < WAITER_COUNT; i++) {
        g_waiterResults[i] = OS_EUNKNOWN;
        assert(pthread_create(&threads[i], NULL, __Waiter, (void*)(intptr_t)i) == 0);
    }
    assert(__WaitFor(__AllBlocked));

    assert(DMAIOMMUStartFinish() == OS_EOK);
    assert(__WaitFor(__AllDone));
    for (int i = 0; i < WAITER_COUNT; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
        assert(g_waiterResults[i] == OS_EOK);
    }
    assert(g_wakeCalls == 1 && g_errors == 0);
}

int
main(void)
{
    TestNothingToStart();
    TestBeginAndFinishRules();
    TestFinishedBeforeWait();
    TestWokenWithSharedDeadline();
    TestTimeoutAndLateFinish();
    TestWallClockJump();
    TestEarlyWake();
    TestFinishBeforeSleep();
    TestWaitError();
    TestWakeError();
    TestOneFinishWakesEveryWaiter();
    printf("DMA IOMMU start tests passed\n");
    return 0;
}
