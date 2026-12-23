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
 * The client program of the ring full test. The service (ringfull.c) starts it with
 * the name of a group, and it runs the cases of that group. It starts itself again
 * for the clients that must be programs of their own (children.c), as a program whose
 * send does not return cannot watch the service. ringfull.c describes the cases and
 * the result lines.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <internal/_utils.h>
#include <os/services/process.h>
#include <os/usched/job.h>
#include <string.h>

#include "calls.h"
#include "children.h"

#define __PROGRAM_PATH       "/initfs/bin/ringclient.run"

// A call must be answered within the first time. After the second one the test stops
// waiting for it, and the case makes no more calls.
#define __CALL_ALLOWED_MS    100
#define __CALL_LIMIT_MS      5000

// The time between two calls, and how many of them must fall into the time in which
// the ring is full. A few late calls are logged one by one.
#define __CALL_DELAY_MS      20
#define __FULL_CALLS         10
#define __LATE_CALLS_LOGGED  3

// The longest time a client program may run.
#define __CHILD_LIMIT_MS     150000

// Case 3: events to send, calls after the last one, and its time limit. Also how long
// the subscriber gets to start.
#define __EVENTS             3000
#define __CALLS_AFTER_EVENTS 50
#define __EVENTS_LIMIT_MS    60000
#define __SUBSCRIBE_LIMIT_MS 20000

// Case 4: calls after the subscriber ended.
#define __CALLS_AFTER_END    20

// Case 6: requests that wait, one more than the 64 receive buffers of a service. The
// last one is only read when another has ended, so the service lets them go when all
// buffers are in use.
#define __WAITERS            65
#define __RECEIVE_BUFFERS    64

enum __ChildState {
    __CHILD_RUNNING,
    __CHILD_ENDED,
    __CHILD_LOST // It did not end in time, or could not be joined.
};

// A client program and the job that joins it.
struct __Child {
    const char*       Mode;
    uuid_t            Handle;
    enum __ChildState State;
    int               ExitCode;
};

// The calls that a case made while the ring of another program was full.
struct __Watch {
    int                  Case;
    int                  Calls;
    int                  FullCalls;
    int                  Late;
    int                  Unanswered;
    unsigned int         SlowestMs;
    struct RingTestState Last; // The last answer.
};

static int g_failedCases = 0;

static void
__PassCase(
    _In_ int number)
{
    NOTICE("ringfull: PASS case %i", number);
}

static void
__FailCase(
    _In_ int         number,
    _In_ const char* reason)
{
    ERROR("ringfull: FAIL case %i %s", number, reason);
    g_failedCases++;
}

static void
__JoinJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Child* child = argument;
    oserr_t         oserr;
    _CRT_UNUSED(cancellationToken);

    oserr = OSProcessJoin(child->Handle, __CHILD_LIMIT_MS, &child->ExitCode);
    if (oserr != OS_EOK) {
        ERROR("ringfull: %s (process %u) did not end: %u", child->Mode, child->Handle, oserr);
        child->State = __CHILD_LOST;
        return;
    }
    NOTICE("ringfull: %s (process %u) returned %i", child->Mode, child->Handle, child->ExitCode);
    child->State = __CHILD_ENDED;
}

// Starts this program in another mode, and a job that waits for its end. The child must
// stay valid until its state changes, so it is static.
static oserr_t
__StartChild(
    _In_ const char*     mode,
    _In_ struct __Child* child)
{
    OSProcessOptions_t* options;
    OSProcessIdentity_t identity;
    oserr_t             oserr;

    options = OSProcessOptionsNew();
    if (options == NULL) {
        ERROR("ringfull: allocating the options of %s failed", mode);
        return OS_EOOM;
    }
    OSProcessOptionsSetArguments(options, mode);

    oserr = OSProcessSpawn(__PROGRAM_PATH, options, &identity);
    OSProcessOptionsDelete(options);
    if (oserr != OS_EOK) {
        ERROR("ringfull: starting %s failed: %u", mode, oserr);
        return oserr;
    }

    child->Mode = mode;
    child->Handle = identity.Process;
    child->State = __CHILD_RUNNING;
    child->ExitCode = -1;
    if (usched_job_queue(__JoinJob, child) == UUID_INVALID) {
        ERROR("ringfull: queueing the join of %s failed: errno %i", mode, errno);
        return OS_EOOM;
    }
    return OS_EOK;
}

static void
__WaitForChild(
    _In_ struct __Child* child)
{
    while (child->State == __CHILD_RUNNING) {
        RingTestSleep(__CALL_DELAY_MS);
    }
}

// Makes one call and waits a moment. On OS_EOK the answer is in watch->Last.
static oserr_t
__WatchCall(
    _In_ struct __Watch* watch)
{
    struct RingTestState state;
    unsigned int         tookMs;
    oserr_t              oserr;

    oserr = RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs);
    watch->Calls++;
    if (tookMs > watch->SlowestMs) {
        watch->SlowestMs = tookMs;
    }

    if (oserr != OS_EOK) {
        watch->Unanswered++;
        WARNING("ringfull: case %i: call %i got no answer in %u ms: %u", watch->Case, watch->Calls, tookMs, oserr);
    } else {
        watch->Last = state;
        if (tookMs > __CALL_ALLOWED_MS) {
            watch->Late++;
            if (watch->Late <= __LATE_CALLS_LOGGED) {
                WARNING("ringfull: case %i: call %i took %u ms", watch->Case, watch->Calls, tookMs);
            }
        }
    }
    RingTestSleep(__CALL_DELAY_MS);
    return oserr;
}

// Logs the calls of a case. Returns NULL when all were answered in time, or else what
// went wrong. Late calls alone can come from a busy host, a missing answer cannot.
static const char*
__EndWatch(
    _In_ struct __Watch* watch)
{
    NOTICE("ringfull: case %i: %i calls, %i while the ring was full, slowest %u ms, %i late, %i without an answer",
           watch->Case, watch->Calls, watch->FullCalls, watch->SlowestMs, watch->Late, watch->Unanswered);
    if (watch->Unanswered != 0) {
        return "a call to the service got no answer";
    }
    if (watch->Late != 0) {
        return "the service answered every call, but some of them late";
    }
    return NULL;
}

// Case 1: another program calls the service while the client does not read. Case 2: the
// client reads. The client logs what it saw, and that case 2 runs.
static void
__RunFlood(void)
{
    static struct __Child child;
    struct __Watch        watch = { .Case = 1 };
    const char*           problem;

    NOTICE("ringfull: running case 1");
    if (__StartChild("flood-client", &child) != OS_EOK) {
        __FailCase(1, "the client did not start");
        __FailCase(2, "the client did not start");
        return;
    }

    while (child.State == __CHILD_RUNNING && watch.Unanswered == 0) {
        if (__WatchCall(&watch) != OS_EOK) {
            continue;
        }
        if (watch.Last.Answered > RING_TEST_CAPACITY && watch.Last.Step != RING_TEST_STEP_READING) {
            watch.FullCalls++;
        }
    }
    NOTICE("ringfull: case 1: the service sent %u answers and got %u requests twice",
           watch.Last.Answered, watch.Last.Repeated);

    // A service that stopped can take the whole system down. So case 1 gets its result
    // before the client is done.
    problem = __EndWatch(&watch);
    if (problem != NULL) {
        __FailCase(1, problem);
    } else if (child.State != __CHILD_ENDED || (child.ExitCode & RING_TEST_EXIT_FIRST_FAILED) != 0) {
        __FailCase(1, "the client could not make its requests");
    } else if (watch.FullCalls < __FULL_CALLS) {
        __FailCase(1, "too few calls were made while the ring was full");
    } else {
        __PassCase(1);
    }

    __WaitForChild(&child);
    if (child.State != __CHILD_ENDED || (child.ExitCode & RING_TEST_EXIT_SECOND_FAILED) != 0) {
        __FailCase(2, "the answers did not come once and in order");
    } else {
        __PassCase(2);
    }
}

// Waits until the subscriber gets events.
static oserr_t
__WaitForSubscriber(void)
{
    struct RingTestState state;
    unsigned int         tookMs;
    uint64_t             start = RingTestNow();
    oserr_t              oserr;

    do {
        RingTestSleep(__CALL_DELAY_MS);
        oserr = RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (state.Step == RING_TEST_STEP_SUBSCRIBED) {
            return OS_EOK;
        }
    } while (RingTestNow() - start < __SUBSCRIBE_LIMIT_MS);
    return OS_ETIMEOUT;
}

// Case 3. The events are sent and calls are made at the same time.
static void
__RunEvents(void)
{
    struct vali_link_message message;
    struct __Watch           watch = { .Case = 3 };
    uint64_t                 start = RingTestNow();
    int                      callsLeft = __CALLS_AFTER_EVENTS;
    const char*              problem;

    RingTestMessage(&message);
    if (test_ringfull_send_events(GetGrachtClient(), &message.base, __EVENTS) != 0) {
        __FailCase(3, "the request for events could not be sent");
        return;
    }

    while (callsLeft > 0 && watch.Unanswered == 0 && RingTestNow() - start < __EVENTS_LIMIT_MS) {
        if (__WatchCall(&watch) != OS_EOK) {
            continue;
        }
        if (watch.Last.Events > RING_TEST_CAPACITY) {
            watch.FullCalls++;
        }
        if (watch.Last.Events >= __EVENTS) {
            callsLeft--;
        }
    }
    NOTICE("ringfull: case 3: the service sent %u of %i events, a ring holds %i",
           watch.Last.Events, __EVENTS, RING_TEST_CAPACITY);

    problem = __EndWatch(&watch);
    if (problem != NULL) {
        __FailCase(3, problem);
    } else if (watch.Last.Events != __EVENTS) {
        __FailCase(3, "the service did not send all events");
    } else if (watch.FullCalls < __FULL_CALLS) {
        __FailCase(3, "too few calls were made while the ring was full");
    } else {
        __PassCase(3);
    }
}

// Case 3 and then case 4, in which the subscriber ends.
static void
__RunSubscriber(void)
{
    static struct __Child child;
    struct __Watch        watch = { .Case = 4 };
    const char*           problem;
    oserr_t               oserr;

    NOTICE("ringfull: running case 3");
    oserr = __StartChild("subscriber-client", &child);
    if (oserr == OS_EOK) {
        oserr = __WaitForSubscriber();
    }
    if (oserr != OS_EOK) {
        ERROR("ringfull: case 3: there is no subscriber: %u", oserr);
        __FailCase(3, "the subscriber did not start");
        __FailCase(4, "the subscriber did not start");
        return;
    }
    __RunEvents();

    NOTICE("ringfull: running case 4");
    if (RingTestSetStep(RING_TEST_STEP_END) != OS_EOK) {
        __FailCase(4, "the subscriber could not be told to end");
        return;
    }
    __WaitForChild(&child);
    for (int i = 0; i < __CALLS_AFTER_END && watch.Unanswered == 0; i++) {
        (void)__WatchCall(&watch);
    }

    problem = __EndWatch(&watch);
    if (problem != NULL) {
        __FailCase(4, problem);
    } else if (child.State != __CHILD_ENDED || child.ExitCode != 0) {
        __FailCase(4, "the subscriber did not end as it should");
    } else {
        __PassCase(4);
    }
}

// Case 5. The client program does all of it.
static void
__RunEnd(void)
{
    static struct __Child child;

    NOTICE("ringfull: running case 5");
    if (__StartChild("end-client", &child) != OS_EOK) {
        __FailCase(5, "the client did not start");
        return;
    }
    __WaitForChild(&child);
    if (child.State != __CHILD_ENDED) {
        __FailCase(5, "a call did not end");
    } else if (child.ExitCode != 0) {
        __FailCase(5, "the calls did not end with an error");
    } else {
        __PassCase(5);
    }
}

// Case 6. No ring gets full here, so this program sends the requests itself.
static void
__RunWaiters(void)
{
    static struct vali_link_message messages[__WAITERS];
    struct RingTestAnswers          answers;
    struct RingTestState            state;
    gracht_client_t*                client;
    unsigned int                    tookMs;
    oserr_t                         oserr;

    NOTICE("ringfull: running case 6");
    client = RingTestClientCreate();
    if (client == NULL) {
        __FailCase(6, "there is no client");
        return;
    }

    for (int i = 0; i < __WAITERS; i++) {
        RingTestMessage(&messages[i]);
        if (test_ringfull_hold(client, &messages[i].base, (uint32_t)i, __RECEIVE_BUFFERS) != 0) {
            ERROR("ringfull: case 6: request %i could not be sent: errno %i", i, errno);
            __FailCase(6, "the requests could not be sent");
            return;
        }
    }
    RingTestReadAnswers(client, messages, __WAITERS, test_ringfull_hold_result, &answers);
    NOTICE("ringfull: case 6: of %i requests %i were answered, %i failed, %i got a wrong number, %i came again",
           __WAITERS, answers.Read, answers.Failed, answers.Wrong, answers.Repeated);

    oserr = RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs);
    NOTICE("ringfull: case 6: one more call returned %u after %u ms, %u requests waited at one time",
           oserr, tookMs, state.Waiting);
    gracht_client_shutdown(client);

    if (answers.Read != __WAITERS || answers.Repeated != 0 || answers.Broken != 0) {
        __FailCase(6, "the waiting requests were not answered once each");
    } else if (oserr != OS_EOK) {
        __FailCase(6, "the call after them was not answered");
    } else if (state.Waiting < __RECEIVE_BUFFERS) {
        __FailCase(6, "too few requests waited at one time");
    } else {
        __PassCase(6);
    }
}

// Runs a group and logs the last line of the test.
static int
__RunGroup(
    _In_ void (*groupFn)(void))
{
    if (RingTestFindService() != OS_EOK) {
        ERROR("ringfull: FAIL the service is not there");
        return 1;
    }

    groupFn();
    if (g_failedCases != 0) {
        ERROR("ringfull: FAIL %i cases", g_failedCases);
        return 1;
    }
    NOTICE("ringfull: PASS all");
    return 0;
}

int main(int argc, char** argv)
{
    const char* mode = argc > 0 ? argv[argc - 1] : "";

    if (strcmp(mode, "flood") == 0) {
        return __RunGroup(__RunFlood);
    } else if (strcmp(mode, "subscriber") == 0) {
        return __RunGroup(__RunSubscriber);
    } else if (strcmp(mode, "end") == 0) {
        return __RunGroup(__RunEnd);
    } else if (strcmp(mode, "waiters") == 0) {
        return __RunGroup(__RunWaiters);
    } else if (strcmp(mode, "flood-client") == 0) {
        return RingTestFloodMain();
    } else if (strcmp(mode, "subscriber-client") == 0) {
        return RingTestSubscriberMain();
    } else if (strcmp(mode, "end-client") == 0) {
        return RingTestEndMain();
    }
    ERROR("ringfull: FAIL the argument is \"%s\"", mode);
    return 2;
}
