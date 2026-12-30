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
 * Thread end test. A test program, never part of the normal system: it is
 * built by testing/thread_end_boot.py and only goes into its test images.
 *
 * When a thread exits, the kernel ends the threads it created as well. Such a
 * child is "marked" first (state TERMINATING). It must finish the system call
 * it is in and may only end after that (docs/thread-end-design.md). This
 * program marks threads in different places, many times, and checks that every
 * one of them ends and leaves nothing half done.
 *
 * Threads of a case:
 *
 *   case thread    runs the rounds of one case and checks them
 *     joiners      wait in ThreadsJoin, one for each thread that is to end
 *     waiters      only "wake": wait on a futex that the children wake
 *     target       only "join": the thread that the children join
 *     parent       new in every round, ends when the case thread says so
 *       children   new in every round, marked when the parent ends
 *
 * The thread that calls ThreadsCreate becomes the parent of the new thread. The
 * case thread does not exit during a round, so only the children are marked.
 *
 * It runs as a system service: processd starts every service in the initial
 * ramdisk and hands it no command line. The arguments are built into the
 * program as one text line, THREADEND_ARGUMENTS, which the image builder sets:
 * the number of seconds to wait first, then the cases to run in order. A case
 * may be followed by a colon and its number of rounds. For example:
 *
 *   5 sleep futex wake:1000
 *
 * The cases, by what the children do when they are marked:
 *
 *   sleep   sleep for 60 seconds
 *   futex   wait on a futex that nobody wakes, without a deadline
 *   join    join a thread that does not end
 *   calls   make short system calls in a loop
 *   spin    run in user code without a system call
 *   wake    wake a futex in a loop, which other threads wait on
 *   mixed   all of the above at the same time
 *
 * Result lines:
 *   threadend: PASS <case> <numbers>
 *   threadend: FAIL <case> <reason>
 *   threadend: PASS all <count> cases, or
 *   threadend: FAIL <count> of <count> cases   (the last line)
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <internal/_utils.h>
#include <os/futex.h>
#include <os/threads.h>
#include <os/time.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef THREADEND_ARGUMENTS
#define THREADEND_ARGUMENTS ""
#endif

#define __CHILDREN_MAX 4
#define __WAITERS_MAX  2
#define __CASES_MAX    16

// The longest reason in a FAIL line. A log message holds 255 characters.
#define __REASON_LENGTH 200

// One joiner for the parent and one for each child.
#define __JOINERS_MAX   (__CHILDREN_MAX + 1)
#define __PARENT_JOINER __CHILDREN_MAX

// A marked thread must be joined within the limit. The scheduler runs the threads
// of a lower queue only when every higher queue is empty, and moves them all up
// once every 5 seconds (SCHEDULER_BOOST_MS). The parent needs a turn or two to exit
// and the child one more to end. While busy threads share the core, each turn can
// take that long, so the limit is above three of them. A case waits a little
// longer before it gives up, so the log can tell a slow end from a thread that never
// ends. The children sleep much longer than that.
#define __JOIN_LIMIT_MS    20000
#define __JOIN_GIVE_UP_MS  25000
#define __CHILD_SLEEP_MS   60000

// How long a step before the end of the parent may take, such as starting the
// threads. It only ends a case that cannot go on.
#define __STEP_LIMIT_MS    30000

// How often a case thread looks at the threads of a round, and the test thread at a
// case. Every sleep writes a line to the log of a kernel with trace, so these are
// not shorter than needed.
#define __POLL_MS          5
#define __CASE_POLL_MS     50

// Time for the joiners to get from their last user instruction into the wait of
// ThreadsJoin. The kernel does not keep a finished thread, so a joiner that comes
// too late finds no thread and gets no exit code.
#define __JOINER_SETTLE_MS 5

// A child that loops must have made this many passes before its parent ends, so
// it is marked in the loop.
#define __LOOP_PASSES      20

// The first exit code of a parent. Each round uses the next one.
#define __EXIT_CODE_BASE   1000

// Exit codes of threads that were not marked.
#define __EXIT_CODE_RETURNED 1
#define __EXIT_CODE_TARGET   77

enum __CaseType {
    __CASE_SLEEP,
    __CASE_FUTEX,
    __CASE_JOIN,
    __CASE_CALLS,
    __CASE_SPIN,
    __CASE_WAKE,
    __CASE_MIXED
};

// Values of a futex that holds threads back until they may go on.
enum __Gate {
    __GATE_CLOSED,
    __GATE_OPEN
};

enum __JoinerState {
    __JOINER_IDLE,
    __JOINER_REQUESTED,
    __JOINER_JOINING,
    __JOINER_DONE,
    __JOINER_STOPPED
};

// STUCK means that a thread of the case never ended or never started.
enum __CaseState {
    __CASE_RUNNING,
    __CASE_ENDED,
    __CASE_STUCK
};

struct __Case;

// What a case is called, how often it runs and how many children it has. The
// mixed case runs the other cases with MixedRounds.
struct __CaseKind {
    const char*     Name;
    enum __CaseType Type;
    int             Rounds;
    int             MixedRounds;
    int             Children;
};

// A thread that joins the target it is given and stores the result. The state is
// a futex. Everything else is valid for the case thread in state DONE.
struct __Joiner {
    _Atomic(int)  State;
    uuid_t        Target;
    oserr_t       Status;
    int           ExitCode;
    OSTimestamp_t DoneAt;
};

// A thread that is marked when its parent ends. Passes counts the turns of a
// child that loops.
struct __Child {
    struct __Case* Case;
    int            Index;
    uuid_t         ThreadId;
    _Atomic(int)   Passes;
};

// A thread that waits on WakeFutex of the case. It is never marked.
struct __Waiter {
    struct __Case*        Case;
    uuid_t                ThreadId;
    _Atomic(int)          Gate;
    _Atomic(unsigned int) Wakes;
};

// Numbers for the result line. SlowestMs is the longest time from the end
// request of a parent until one of its threads was joined.
struct __CaseNumbers {
    int          Rounds;
    int          Joined;
    int          LateJoins;
    unsigned int SlowestMs;
    unsigned int Passes;
    unsigned int Wakes;
    unsigned int TimeMs;
};

// One case with its threads. It lives on the heap. Threads that are stuck still use
// it, so it is only freed when every thread of the case has ended.
struct __Case {
    const struct __CaseKind* Kind;
    const char*              Prefix;
    int                      Rounds;
    _Atomic(int)             State;
    int                      Failures;
    char                     FirstFailure[__REASON_LENGTH];

    struct __Joiner          Joiners[__JOINERS_MAX];
    uuid_t                   JoinerIds[__JOINERS_MAX];
    struct __Waiter          Waiters[__WAITERS_MAX];
    _Atomic(int)             WakeFutex;
    uuid_t                   TargetId;
    _Atomic(int)             TargetGate;

    // Set again for every round.
    struct __Child           Children[__CHILDREN_MAX];
    uuid_t                   ParentId;
    int                      ExitCode;
    _Atomic(int)             CreateStatus;
    _Atomic(int)             ParentReady;
    _Atomic(int)             ChildrenReady;
    _Atomic(int)             ChildrenGate;
    _Atomic(int)             ParentGate;
    _Atomic(int)             Returned;
    _Atomic(int)             ReturnedStatus;
    _Atomic(int)             SilentFutex;

    struct __CaseNumbers     Numbers;
};

// The default rounds take less than a minute for AMD64 on QEMU without hardware
// support, and a few minutes for AArch64, where starting a thread takes much longer.
static const struct __CaseKind g_kinds[] = {
    { "sleep", __CASE_SLEEP, 30,  5,  4 },
    { "futex", __CASE_FUTEX, 30,  5,  4 },
    { "join",  __CASE_JOIN,  30,  5,  4 },
    { "calls", __CASE_CALLS, 30,  5,  3 },
    { "spin",  __CASE_SPIN,  30,  5,  2 },
    { "wake",  __CASE_WAKE,  100, 10, 3 },
    { "mixed", __CASE_MIXED, 1,   0,  0 },
};
#define __KIND_COUNT (int)(sizeof(g_kinds) / sizeof(g_kinds[0]))

// How long the children of round N have between the start of their wait and the
// end of the parent. With 0 the request meets a child that is about to block.
static const unsigned int g_markDelaysMs[] = { 0, 10, 1, 3 };
#define __MARK_DELAY_COUNT (int)(sizeof(g_markDelaysMs) / sizeof(g_markDelaysMs[0]))

// Names of the children in the log.
static const char* const g_childNames[__CHILDREN_MAX] = { "child 0", "child 1", "child 2", "child 3" };

static oserr_t
__SleepMs(
    _In_ unsigned int milliseconds)
{
    OSTimestamp_t deadline;
    oserr_t       oserr;

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &deadline);
    if (oserr != OS_EOK) {
        return oserr;
    }
    OSTimestampAddNsec(&deadline, &deadline, (int64_t)milliseconds * 1000000);
    return OSSleep(&deadline, NULL);
}

static unsigned int
__MsBetween(
    _In_ OSTimestamp_t* start,
    _In_ OSTimestamp_t* end)
{
    OSTimestamp_t difference;

    OSTimestampSubtract(&difference, end, start);
    return (unsigned int)((difference.Seconds * 1000) + (difference.Nanoseconds / 1000000));
}

// A deadline of NULL lets the kernel wait without an end. No asynchronous context
// is given, so the calling thread itself blocks in the kernel.
static oserr_t
__FutexWait(
    _In_ _Atomic(int)* futex,
    _In_ int           expected,
    _In_ int           flags)
{
    OSFutexParameters_t parameters = {
        .Futex0 = futex,
        .Expected0 = expected,
        .Flags = FUTEX_FLAG_WAIT | flags,
        .Deadline = NULL
    };
    return OSFutex(&parameters, NULL);
}

// Always makes the system call, also when nobody waits. The kernel reads the
// number of threads to wake from Expected0.
static oserr_t
__FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    OSFutexParameters_t parameters = {
        .Futex0 = futex,
        .Expected0 = count,
        .Flags = FUTEX_FLAG_WAKE | flags
    };
    return OSFutex(&parameters, NULL);
}

// Waits while the futex holds the value. A wait that ends early is repeated.
static oserr_t
__WaitWhile(
    _In_ _Atomic(int)* futex,
    _In_ int           value)
{
    oserr_t oserr;

    while (atomic_load(futex) == value) {
        oserr = __FutexWait(futex, value, FUTEX_FLAG_PRIVATE);
        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {
            ERROR("threadend: waiting on a futex failed: %u", oserr);
            return oserr;
        }
    }
    return OS_EOK;
}

// Stores a new value and wakes the threads that wait for it. OS_ENOENT only
// says that nobody was waiting yet.
static void
__StoreAndWake(
    _In_ _Atomic(int)* futex,
    _In_ int           value,
    _In_ int           count)
{
    oserr_t oserr;

    atomic_store(futex, value);
    oserr = __FutexWake(futex, count, FUTEX_FLAG_PRIVATE);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        WARNING("threadend: waking a futex returned %u", oserr);
    }
}

// Waits until a counter reaches the value. Returns OS_ETIMEOUT when the step
// limit runs out first. It reads the counter again and again, so the check does not
// depend on the futex code under test.
static oserr_t
__WaitForCount(
    _In_ _Atomic(int)* counter,
    _In_ int           value)
{
    oserr_t oserr;

    for (int i = 0; i < __STEP_LIMIT_MS; i += __POLL_MS) {
        if (atomic_load(counter) >= value) {
            return OS_EOK;
        }
        oserr = __SleepMs(__POLL_MS);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_ETIMEOUT;
}

static oserr_t
__CreateThread(
    _In_  ThreadEntry_t entry,
    _In_  void*         argument,
    _In_  const char*   name,
    _Out_ uuid_t*       threadId)
{
    OSThreadParameters_t parameters;

    ThreadParametersInitialize(&parameters);
    parameters.Name = name;
    return ThreadsCreate(threadId, &parameters, entry, argument);
}

// Joins one target after the other until it is stopped.
static int
__JoinerMain(
    _In_ void* argument)
{
    struct __Joiner* joiner = argument;
    int              state;

    for (;;) {
        state = atomic_load(&joiner->State);
        if (state == __JOINER_STOPPED) {
            return 0;
        }
        if (state != __JOINER_REQUESTED) {
            if (__WaitWhile(&joiner->State, state) != OS_EOK) {
                return -1;
            }
            continue;
        }

        joiner->ExitCode = 0;
        atomic_store(&joiner->State, __JOINER_JOINING);
        joiner->Status = ThreadsJoin(joiner->Target, &joiner->ExitCode);
        (void)OSGetTime(OSTimeSource_MONOTONIC, &joiner->DoneAt);
        atomic_store(&joiner->State, __JOINER_DONE);
    }
}

// The thread that the children of the join case join. It ends with its own exit
// code at the end of the case.
static int
__TargetMain(
    _In_ void* argument)
{
    struct __Case* testCase = argument;

    if (__WaitWhile(&testCase->TargetGate, __GATE_CLOSED) != OS_EOK) {
        return -1;
    }
    return __EXIT_CODE_TARGET;
}

// Waits on the futex that the children wake, and counts how often it returns.
// Nobody marks this thread. A waker that stops between taking it off the futex
// list and queuing it leaves this thread waiting for good, as no later wake can
// find it.
static int
__WaiterMain(
    _In_ void* argument)
{
    struct __Waiter* waiter = argument;
    struct __Case*   testCase = waiter->Case;
    oserr_t          oserr;
    int              value;

    for (;;) {
        // The gate opens before the value changes. A waiter that reads the new
        // value sees the open gate, and the kernel refuses a wait on the old one.
        value = atomic_load(&testCase->WakeFutex);
        if (atomic_load(&waiter->Gate) != __GATE_CLOSED) {
            return 0;
        }
        oserr = __FutexWait(&testCase->WakeFutex, value, FUTEX_FLAG_PRIVATE);
        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {
            ERROR("threadend: a waiter failed to wait: %u", oserr);
            return -1;
        }
        atomic_fetch_add(&waiter->Wakes, 1);
    }
}

// One short system call after the other, until the thread is ended. ThreadsYield is
// left out on purpose. A thread that gives up the core before its time slice ends
// stays in the top queue of the scheduler, and threads of lower queues on that core
// only run every 5 seconds. One of them can hold a lock of the whole process, and
// then every thread of this program waits.
static oserr_t
__MakeCalls(
    _In_ struct __Child* child)
{
    OSTimestamp_t now;
    oserr_t       oserr;

    for (;;) {
        oserr = OSGetTime(OSTimeSource_MONOTONIC, &now);
        if (oserr != OS_EOK) {
            return oserr;
        }
        oserr = __FutexWake(&child->Case->SilentFutex, 1, FUTEX_FLAG_PRIVATE);
        if (oserr != OS_ENOENT) {
            return oserr;
        }
        atomic_fetch_add(&child->Passes, 1);
    }
}

// Runs what the case is about. For a marked thread this does not return: a wait
// is broken in the kernel, and the thread ends before it is back in user code.
static oserr_t
__RunChild(
    _In_ struct __Child* child)
{
    struct __Case* testCase = child->Case;
    oserr_t        oserr;
    int            exitCode;

    switch (testCase->Kind->Type) {
        case __CASE_SLEEP:
            return __SleepMs(__CHILD_SLEEP_MS);

        case __CASE_FUTEX:
            // Half of the children use a shared futex, which has another key.
            return __FutexWait(&testCase->SilentFutex, 0, (child->Index & 1) ? FUTEX_FLAG_PRIVATE : 0);

        case __CASE_JOIN:
            return ThreadsJoin(testCase->TargetId, &exitCode);

        case __CASE_CALLS:
            return __MakeCalls(child);

        case __CASE_SPIN:
            for (;;) {
                atomic_fetch_add(&child->Passes, 1);
            }

        case __CASE_WAKE:
            for (;;) {
                oserr = __FutexWake(&testCase->WakeFutex, 1, FUTEX_FLAG_PRIVATE);
                if (oserr != OS_EOK && oserr != OS_ENOENT) {
                    return oserr;
                }
                atomic_fetch_add(&child->Passes, 1);
            }

        default:
            return OS_ENOTSUPPORTED;
    }
}

// A child must not hold a lock of the C library when it is marked, as it never
// gives it back. So it allocates and logs nothing after it reported ready.
static int
__ChildMain(
    _In_ void* argument)
{
    struct __Child* child = argument;
    struct __Case*  testCase = child->Case;
    oserr_t         oserr;

    atomic_fetch_add(&testCase->ChildrenReady, 1);
    while (atomic_load(&testCase->ChildrenGate) == __GATE_CLOSED) {
        (void)__FutexWait(&testCase->ChildrenGate, __GATE_CLOSED, FUTEX_FLAG_PRIVATE);
    }

    oserr = __RunChild(child);
    atomic_store(&testCase->ReturnedStatus, (int)oserr);
    atomic_fetch_add(&testCase->Returned, 1);
    return __EXIT_CODE_RETURNED;
}

// Creates the children, so the kernel makes this thread their parent, and exits
// when the case thread asks for it. The exit marks the children.
static int
__ParentMain(
    _In_ void* argument)
{
    struct __Case* testCase = argument;
    oserr_t        oserr = OS_EOK;

    for (int i = 0; i < testCase->Kind->Children && oserr == OS_EOK; i++) {
        oserr = __CreateThread(
            __ChildMain,
            &testCase->Children[i],
            "te-child",
            &testCase->Children[i].ThreadId
        );
    }
    atomic_store(&testCase->CreateStatus, (int)oserr);
    atomic_store(&testCase->ParentReady, 1);
    (void)__WaitWhile(&testCase->ParentGate, __GATE_CLOSED);
    return testCase->ExitCode;
}

// Logs a failure of the case and counts it. The first one is kept for the end of
// the case, as the kernel drops log messages while many threads are busy.
static void
__Fail(
    _In_ struct __Case* testCase,
    _In_ const char*    format, ...)
{
    char    reason[__REASON_LENGTH];
    va_list arguments;

    va_start(arguments, format);
    (void)vsnprintf(&reason[0], sizeof(reason), format, arguments);
    va_end(arguments);
    if (testCase->Failures == 0) {
        memcpy(&testCase->FirstFailure[0], &reason[0], sizeof(reason));
    }
    testCase->Failures++;
    ERROR("threadend: FAIL %s%s %s", testCase->Prefix, testCase->Kind->Name, &reason[0]);
}

static void
__StartJoiner(
    _In_ struct __Joiner* joiner,
    _In_ uuid_t           target)
{
    joiner->Target = target;
    __StoreAndWake(&joiner->State, __JOINER_REQUESTED, 1);
}

// Waits until the joiner is about to call ThreadsJoin.
static oserr_t
__WaitForJoining(
    _In_ struct __Joiner* joiner)
{
    return __WaitForCount(&joiner->State, __JOINER_JOINING);
}

// Waits for the joiner to be done and checks what it got. startedAt is when the
// end of the target was requested. name says in the log which thread it is.
// Returns OS_ETIMEOUT if the target was not joined in time.
static oserr_t
__CheckJoiner(
    _In_ struct __Case*   testCase,
    _In_ struct __Joiner* joiner,
    _In_ OSTimestamp_t*   startedAt,
    _In_ int              expectedCode,
    _In_ const char*      name)
{
    OSTimestamp_t now;
    oserr_t       oserr;
    unsigned int  elapsed;
    int           round = testCase->Numbers.Rounds;

    while (atomic_load(&joiner->State) != __JOINER_DONE) {
        oserr = OSGetTime(OSTimeSource_MONOTONIC, &now);
        if (oserr != OS_EOK) {
            __Fail(testCase, "round %i: reading the clock failed: %u", round, oserr);
            return oserr;
        }
        if (__MsBetween(startedAt, &now) > __JOIN_GIVE_UP_MS) {
            __Fail(testCase, "round %i: %s (thread %u) was not joined after %u ms", round, name, joiner->Target,
                   __JOIN_GIVE_UP_MS);
            return OS_ETIMEOUT;
        }
        oserr = __SleepMs(__POLL_MS);
        if (oserr != OS_EOK) {
            __Fail(testCase, "round %i: sleeping failed: %u", round, oserr);
            return oserr;
        }
    }

    // The thread was already gone when the joiner looked for it.
    if (joiner->Status == OS_ENOENT) {
        testCase->Numbers.LateJoins++;
        return OS_EOK;
    }
    if (joiner->Status != OS_EOK) {
        __Fail(testCase, "round %i: joining %s (thread %u) returned %u", round, name, joiner->Target,
               joiner->Status);
        return OS_EOK;
    }

    testCase->Numbers.Joined++;
    if (joiner->ExitCode != expectedCode) {
        __Fail(testCase, "round %i: %s (thread %u) has exit code %i, expected %i", round, name, joiner->Target,
               joiner->ExitCode, expectedCode);
    }
    elapsed = __MsBetween(startedAt, &joiner->DoneAt);
    if (elapsed > testCase->Numbers.SlowestMs) {
        testCase->Numbers.SlowestMs = elapsed;
    }
    if (elapsed > __JOIN_LIMIT_MS) {
        __Fail(testCase, "round %i: %s (thread %u) was joined after %u ms, the limit is %u", round, name,
               joiner->Target, elapsed, __JOIN_LIMIT_MS);
    }
    return OS_EOK;
}

// Starts the parent and its children and brings every joiner into its wait. The
// children still wait at their gate.
static oserr_t
__StartRound(
    _In_ struct __Case* testCase)
{
    oserr_t oserr;
    int     round = testCase->Numbers.Rounds;
    int     children = testCase->Kind->Children;

    testCase->ExitCode = __EXIT_CODE_BASE + round;
    atomic_store(&testCase->CreateStatus, (int)OS_EOK);
    atomic_store(&testCase->ParentReady, 0);
    atomic_store(&testCase->ChildrenReady, 0);
    atomic_store(&testCase->ChildrenGate, __GATE_CLOSED);
    atomic_store(&testCase->ParentGate, __GATE_CLOSED);
    atomic_store(&testCase->Returned, 0);
    for (int i = 0; i < children; i++) {
        testCase->Children[i].Case = testCase;
        testCase->Children[i].Index = i;
        testCase->Children[i].ThreadId = UUID_INVALID;
        atomic_store(&testCase->Children[i].Passes, 0);
    }

    oserr = __CreateThread(__ParentMain, testCase, "te-parent", &testCase->ParentId);
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: creating the parent failed: %u", round, oserr);
        return oserr;
    }
    oserr = __WaitForCount(&testCase->ParentReady, 1);
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: the parent did not start: %u", round, oserr);
        return oserr;
    }
    oserr = (oserr_t)atomic_load(&testCase->CreateStatus);
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: creating a child failed: %u", round, oserr);
        return oserr;
    }
    oserr = __WaitForCount(&testCase->ChildrenReady, children);
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: only %i of %i children started: %u", round,
               atomic_load(&testCase->ChildrenReady), children, oserr);
        return oserr;
    }

    __StartJoiner(&testCase->Joiners[__PARENT_JOINER], testCase->ParentId);
    for (int i = 0; i < children; i++) {
        __StartJoiner(&testCase->Joiners[i], testCase->Children[i].ThreadId);
    }
    oserr = __WaitForJoining(&testCase->Joiners[__PARENT_JOINER]);
    for (int i = 0; i < children && oserr == OS_EOK; i++) {
        oserr = __WaitForJoining(&testCase->Joiners[i]);
    }
    if (oserr == OS_EOK) {
        oserr = __SleepMs(__JOINER_SETTLE_MS);
    }
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: the joiners did not start: %u", round, oserr);
    }
    return oserr;
}

// Lets the children go and gives them time to get where they are to be marked.
static oserr_t
__ReleaseChildren(
    _In_ struct __Case* testCase)
{
    oserr_t oserr;
    int     round = testCase->Numbers.Rounds;

    __StoreAndWake(&testCase->ChildrenGate, __GATE_OPEN, testCase->Kind->Children);
    if (testCase->Kind->Type == __CASE_CALLS || testCase->Kind->Type == __CASE_SPIN ||
        testCase->Kind->Type == __CASE_WAKE) {
        for (int i = 0; i < testCase->Kind->Children; i++) {
            oserr = __WaitForCount(&testCase->Children[i].Passes, __LOOP_PASSES);
            if (oserr != OS_EOK) {
                __Fail(testCase, "round %i: child %i did not loop: %u", round, i, oserr);
                return oserr;
            }
        }
        return OS_EOK;
    }

    if (g_markDelaysMs[round % __MARK_DELAY_COUNT] == 0) {
        return OS_EOK;
    }
    oserr = __SleepMs(g_markDelaysMs[round % __MARK_DELAY_COUNT]);
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: sleeping failed: %u", round, oserr);
    }
    return oserr;
}

// Changes the value of the futex and wakes it once. Every waiter must count
// another wake, whether it slept or was on its way into the wait.
static oserr_t
__CheckWaiters(
    _In_ struct __Case* testCase)
{
    unsigned int before[__WAITERS_MAX];
    unsigned int slept = 0;
    oserr_t      oserr;
    int          round = testCase->Numbers.Rounds;

    for (int i = 0; i < __WAITERS_MAX; i++) {
        before[i] = atomic_load(&testCase->Waiters[i].Wakes);
    }
    __StoreAndWake(&testCase->WakeFutex, atomic_load(&testCase->WakeFutex) + 1, __WAITERS_MAX);
    for (int i = 0; i < __WAITERS_MAX; i++) {
        while (atomic_load(&testCase->Waiters[i].Wakes) == before[i]) {
            if (slept >= __JOIN_LIMIT_MS) {
                __Fail(testCase, "round %i: waiter %i (thread %u) is lost after %u wakes", round, i,
                       testCase->Waiters[i].ThreadId, before[i]);
                return OS_ETIMEOUT;
            }
            oserr = __SleepMs(__POLL_MS);
            if (oserr != OS_EOK) {
                __Fail(testCase, "round %i: sleeping failed: %u", round, oserr);
                return oserr;
            }
            slept += __POLL_MS;
        }
    }
    return OS_EOK;
}

// Checks what the ended children left behind: none of them came back to user code
// from its wait or loop, none still runs, and none is still in a futex list.
static oserr_t
__CheckAfterEnd(
    _In_ struct __Case* testCase)
{
    int     passes[__CHILDREN_MAX];
    oserr_t oserr;
    int     round = testCase->Numbers.Rounds;

    for (int i = 0; i < testCase->Kind->Children; i++) {
        passes[i] = atomic_load(&testCase->Children[i].Passes);
        testCase->Numbers.Passes += (unsigned int)passes[i];
    }

    if (testCase->Kind->Type == __CASE_WAKE) {
        oserr = __CheckWaiters(testCase);
        if (oserr != OS_EOK) {
            return oserr;
        }
    } else if (testCase->Kind->Type == __CASE_FUTEX) {
        for (int i = 0; i < 2; i++) {
            oserr = __FutexWake(&testCase->SilentFutex, __CHILDREN_MAX, i ? FUTEX_FLAG_PRIVATE : 0);
            if (oserr != OS_ENOENT) {
                __Fail(testCase, "round %i: an ended child is still in a futex list: %u", round, oserr);
            }
        }
    }

    if (atomic_load(&testCase->Returned) != 0) {
        __Fail(testCase, "round %i: %i children returned to user code, the last with status %u", round,
               atomic_load(&testCase->Returned), (unsigned int)atomic_load(&testCase->ReturnedStatus));
    }
    for (int i = 0; i < testCase->Kind->Children; i++) {
        if (atomic_load(&testCase->Children[i].Passes) != passes[i]) {
            __Fail(testCase, "round %i: child %i runs after it was joined", round, i);
        }
    }
    return OS_EOK;
}

// One round: start the threads, bring the children where they are to be marked,
// end the parent, and check every thread. An error means that a thread is stuck
// or could not be started, so the case cannot go on.
static oserr_t
__RunRound(
    _In_ struct __Case* testCase)
{
    OSTimestamp_t endedAt;
    oserr_t       oserr;

    oserr = __StartRound(testCase);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __ReleaseChildren(testCase);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &endedAt);
    if (oserr != OS_EOK) {
        __Fail(testCase, "round %i: reading the clock failed: %u", testCase->Numbers.Rounds, oserr);
        return oserr;
    }
    __StoreAndWake(&testCase->ParentGate, __GATE_OPEN, 1);

    oserr = __CheckJoiner(testCase, &testCase->Joiners[__PARENT_JOINER], &endedAt, testCase->ExitCode,
                           "the parent");
    if (oserr != OS_EOK) {
        return oserr;
    }
    for (int i = 0; i < testCase->Kind->Children; i++) {
        oserr = __CheckJoiner(testCase, &testCase->Joiners[i], &endedAt, testCase->ExitCode,
                               g_childNames[i]);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return __CheckAfterEnd(testCase);
}

// Starts the threads that stay for the whole case.
static oserr_t
__StartCase(
    _In_ struct __Case* testCase)
{
    oserr_t oserr;

    for (int i = 0; i < __JOINERS_MAX; i++) {
        oserr = __CreateThread(__JoinerMain, &testCase->Joiners[i], "te-joiner", &testCase->JoinerIds[i]);
        if (oserr != OS_EOK) {
            __Fail(testCase, "creating a joiner failed: %u", oserr);
            return oserr;
        }
    }
    if (testCase->Kind->Type == __CASE_JOIN) {
        oserr = __CreateThread(__TargetMain, testCase, "te-target", &testCase->TargetId);
        if (oserr != OS_EOK) {
            __Fail(testCase, "creating the join target failed: %u", oserr);
            return oserr;
        }
    }
    if (testCase->Kind->Type == __CASE_WAKE) {
        for (int i = 0; i < __WAITERS_MAX; i++) {
            testCase->Waiters[i].Case = testCase;
            oserr = __CreateThread(__WaiterMain, &testCase->Waiters[i], "te-waiter",
                                   &testCase->Waiters[i].ThreadId);
            if (oserr != OS_EOK) {
                __Fail(testCase, "creating a waiter failed: %u", oserr);
                return oserr;
            }
        }
    }
    return OS_EOK;
}

// Ends a thread that stayed for the whole case through its gate and joins it with
// the first joiner. This also shows that the marked threads left it intact.
static oserr_t
__StopStayingThread(
    _In_ struct __Case* testCase,
    _In_ uuid_t         threadId,
    _In_ _Atomic(int)*  gate,
    _In_ int            exitCode,
    _In_ const char*    name)
{
    OSTimestamp_t endedAt;
    oserr_t       oserr;

    __StartJoiner(&testCase->Joiners[0], threadId);
    oserr = __WaitForJoining(&testCase->Joiners[0]);
    if (oserr == OS_EOK) {
        oserr = __SleepMs(__JOINER_SETTLE_MS);
    }
    if (oserr == OS_EOK) {
        oserr = OSGetTime(OSTimeSource_MONOTONIC, &endedAt);
    }
    if (oserr != OS_EOK) {
        __Fail(testCase, "stopping %s failed: %u", name, oserr);
        return oserr;
    }
    __StoreAndWake(gate, __GATE_OPEN, 1);
    if (testCase->Kind->Type == __CASE_WAKE) {
        __StoreAndWake(&testCase->WakeFutex, atomic_load(&testCase->WakeFutex) + 1, __WAITERS_MAX);
    }
    return __CheckJoiner(testCase, &testCase->Joiners[0], &endedAt, exitCode, name);
}

// Ends the threads that stayed for the whole case. The joiners are joined by the
// case thread itself. One that has already gone gives OS_ENOENT.
static oserr_t
__StopCase(
    _In_ struct __Case* testCase)
{
    oserr_t oserr;
    int     exitCode;

    if (testCase->Kind->Type == __CASE_JOIN) {
        oserr = __StopStayingThread(testCase, testCase->TargetId, &testCase->TargetGate, __EXIT_CODE_TARGET,
                                    "the join target");
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    if (testCase->Kind->Type == __CASE_WAKE) {
        for (int i = 0; i < __WAITERS_MAX; i++) {
            testCase->Numbers.Wakes += atomic_load(&testCase->Waiters[i].Wakes);
            oserr = __StopStayingThread(testCase, testCase->Waiters[i].ThreadId, &testCase->Waiters[i].Gate, 0,
                                        "a waiter");
            if (oserr != OS_EOK) {
                return oserr;
            }
        }
    }
    for (int i = 0; i < __JOINERS_MAX; i++) {
        __StoreAndWake(&testCase->Joiners[i].State, __JOINER_STOPPED, 1);
        oserr = ThreadsJoin(testCase->JoinerIds[i], &exitCode);
        if (oserr != OS_EOK && oserr != OS_ENOENT) {
            __Fail(testCase, "stopping joiner %i returned %u", i, oserr);
            return oserr;
        }
    }
    return OS_EOK;
}

// Runs every round of a case. A round that could not be completed ends the case.
static int
__CaseMain(
    _In_ void* argument)
{
    struct __Case*        testCase = argument;
    struct __CaseNumbers* numbers = &testCase->Numbers;
    OSTimestamp_t         startedAt = { 0 };
    OSTimestamp_t         endedAt = { 0 };
    oserr_t               oserr;

    (void)OSGetTime(OSTimeSource_MONOTONIC, &startedAt);
    oserr = __StartCase(testCase);
    while (oserr == OS_EOK && numbers->Rounds < testCase->Rounds) {
        oserr = __RunRound(testCase);
        if (oserr == OS_EOK) {
            numbers->Rounds++;
        }
    }
    if (oserr == OS_EOK) {
        oserr = __StopCase(testCase);
    }

    // A late join proves that the thread ended, but gives no exit code.
    if (numbers->LateJoins > numbers->Joined) {
        __Fail(testCase, "%i joins came too late, only %i gave an exit code", numbers->LateJoins, numbers->Joined);
    }
    (void)OSGetTime(OSTimeSource_MONOTONIC, &endedAt);
    numbers->TimeMs = __MsBetween(&startedAt, &endedAt);
    atomic_store(&testCase->State, oserr == OS_EOK ? __CASE_ENDED : __CASE_STUCK);
    return 0;
}

static struct __Case*
__NewCase(
    _In_ const struct __CaseKind* kind,
    _In_ const char*              prefix,
    _In_ int                      rounds)
{
    struct __Case* testCase = calloc(1, sizeof(struct __Case));

    if (testCase == NULL) {
        ERROR("threadend: FAIL %s%s allocating the case failed", prefix, kind->Name);
        return NULL;
    }
    testCase->Kind = kind;
    testCase->Prefix = prefix;
    testCase->Rounds = rounds;
    return testCase;
}

// Starts a case in its own thread. Returns NULL if that failed.
static struct __Case*
__LaunchCase(
    _In_ const struct __CaseKind* kind,
    _In_ const char*              prefix,
    _In_ int                      rounds)
{
    struct __Case* testCase = __NewCase(kind, prefix, rounds);
    uuid_t         threadId;
    oserr_t        oserr;

    if (testCase == NULL) {
        return NULL;
    }
    oserr = __CreateThread(__CaseMain, testCase, "te-case", &threadId);
    if (oserr != OS_EOK) {
        __Fail(testCase, "creating the case thread failed: %u", oserr);
        free(testCase);
        return NULL;
    }
    return testCase;
}

// Waits until the case has ended or is stuck. The case thread ends every wait of its
// own, so this one has no limit.
static void
__WaitForCase(
    _In_ struct __Case* testCase)
{
    while (atomic_load(&testCase->State) == __CASE_RUNNING) {
        if (__SleepMs(__CASE_POLL_MS) != OS_EOK) {
            ThreadsYield();
        }
    }
}

// Logs the result line of a case that __WaitForCase returned for. Returns its number
// of failures.
static int
__ReportCase(
    _In_ struct __Case* testCase)
{
    struct __CaseNumbers* numbers = &testCase->Numbers;
    int                   failures = testCase->Failures;

    if (failures == 0) {
        NOTICE("threadend: PASS %s%s rounds=%i joined=%i late=%i slowest=%u ms passes=%u wakes=%u time=%u ms",
               testCase->Prefix, testCase->Kind->Name, numbers->Rounds, numbers->Joined, numbers->LateJoins,
               numbers->SlowestMs, numbers->Passes, numbers->Wakes, numbers->TimeMs);
    } else {
        ERROR("threadend: FAIL %s%s %i failures, the first: %s", testCase->Prefix, testCase->Kind->Name,
              failures, &testCase->FirstFailure[0]);
    }
    if (atomic_load(&testCase->State) == __CASE_ENDED) {
        free(testCase);
    }
    return failures;
}

// Runs every other case at the same time. rounds multiplies their rounds. The result
// lines come after the last case has ended, so none of them is dropped from the log.
static int
__RunMixed(
    _In_ int rounds)
{
    struct __Case* cases[__KIND_COUNT] = { NULL };
    int            failures = 0;

    for (int i = 0; i < __KIND_COUNT; i++) {
        if (g_kinds[i].Type != __CASE_MIXED) {
            cases[i] = __LaunchCase(&g_kinds[i], "mixed/", g_kinds[i].MixedRounds * rounds);
            if (cases[i] == NULL) {
                failures++;
            }
        }
    }
    for (int i = 0; i < __KIND_COUNT; i++) {
        if (cases[i] != NULL) {
            __WaitForCase(cases[i]);
        }
    }
    for (int i = 0; i < __KIND_COUNT; i++) {
        if (cases[i] != NULL) {
            failures += __ReportCase(cases[i]);
        }
    }
    if (failures == 0) {
        NOTICE("threadend: PASS mixed rounds=%i", rounds);
    } else {
        ERROR("threadend: FAIL mixed %i failures", failures);
    }
    return failures;
}

// Runs one case and returns its number of failures.
static int
__RunCase(
    _In_ const struct __CaseKind* kind,
    _In_ int                      rounds)
{
    struct __Case* testCase;

    NOTICE("threadend: running %s with %i rounds", kind->Name, rounds);
    if (kind->Type == __CASE_MIXED) {
        return __RunMixed(rounds);
    }
    testCase = __LaunchCase(kind, "", rounds);
    if (testCase == NULL) {
        return 1;
    }
    __WaitForCase(testCase);
    return __ReportCase(testCase);
}

// Reads "<case>" or "<case>:<rounds>". Returns 0 on success.
static int
__ParseCase(
    _In_  char*                     word,
    _Out_ const struct __CaseKind** kindOut,
    _Out_ int*                      roundsOut)
{
    char* rounds = strchr(word, ':');
    char* end;

    if (rounds != NULL) {
        *rounds = '\0';
        rounds++;
    }
    for (int i = 0; i < __KIND_COUNT; i++) {
        if (strcmp(word, g_kinds[i].Name) == 0) {
            *kindOut = &g_kinds[i];
            *roundsOut = g_kinds[i].Rounds;
            if (rounds != NULL) {
                *roundsOut = (int)strtoul(rounds, &end, 10);
                if (*end != '\0' || *roundsOut <= 0) {
                    return -1;
                }
            }
            return 0;
        }
    }
    return -1;
}

static int
__ThreadEndMain(
    _In_ void* argument)
{
    static char              arguments[] = THREADEND_ARGUMENTS;
    const struct __CaseKind* kinds[__CASES_MAX];
    int                      rounds[__CASES_MAX];
    int                      count = 0;
    int                      failed = 0;
    unsigned long            seconds;
    char*                    word;
    char*                    end;
    oserr_t                  oserr;
    _CRT_UNUSED(argument);

    NOTICE("threadend: arguments \"%s\"", THREADEND_ARGUMENTS);
    word = strtok(arguments, " ");
    seconds = word != NULL ? strtoul(word, &end, 10) : 0;
    if (word == NULL || *end != '\0') {
        ERROR("threadend: FAIL the arguments do not start with a number of seconds");
        return -1;
    }
    for (word = strtok(NULL, " "); word != NULL; word = strtok(NULL, " ")) {
        if (count == __CASES_MAX || __ParseCase(word, &kinds[count], &rounds[count])) {
            ERROR("threadend: FAIL the argument \"%s\" is no case", word);
            return -1;
        }
        count++;
    }
    if (count == 0) {
        ERROR("threadend: FAIL the arguments name no case");
        return -1;
    }

    oserr = __SleepMs((unsigned int)seconds * 1000);
    if (oserr != OS_EOK) {
        ERROR("threadend: FAIL waiting %lu seconds: %u", seconds, oserr);
        return -1;
    }

    for (int i = 0; i < count; i++) {
        if (__RunCase(kinds[i], rounds[i]) != 0) {
            failed++;
        }
    }
    if (failed == 0) {
        NOTICE("threadend: PASS all %i cases", count);
    } else {
        ERROR("threadend: FAIL %i of %i cases", failed, count);
    }
    return 0;
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    uuid_t  threadId;
    oserr_t oserr;
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own thread.
    // Its parent is the service's main thread, which does not exit.
    oserr = __CreateThread(__ThreadEndMain, NULL, "te-main", &threadId);
    if (oserr != OS_EOK) {
        ERROR("threadend: FAIL creating the test thread: %u", oserr);
    }
}
