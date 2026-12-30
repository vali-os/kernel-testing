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
 * Ring full test. A test program, never part of the normal system: it is built by
 * testing/ring_full_boot.py and only goes into its test images.
 *
 * Every program has a ring of 16 KiB in which the kernel puts the messages for it.
 * The test fills such rings and checks that nobody but the program that does not
 * read is held up, and that no message is lost or comes twice.
 *
 * This file is the service that all cases talk to. processd starts it with every
 * other service of the ramdisk. It waits, so the boot can finish, and then starts
 * the program ringclient (ringclient.c), which runs the cases. The runner builds the
 * arguments into the service as one text line, RINGFULL_ARGUMENTS: the number of
 * seconds to wait and the group of cases to run. A group is one boot.
 *
 *   Group       Case  What happens
 *   flood       1     A client makes 600 requests and reads no answer for 2 seconds.
 *                     Calls of another program must be answered within 100 ms.
 *               2     The client reads. Each answer comes once and in order.
 *   subscriber  3     A subscriber gets 3,000 events and never reads. Calls of
 *                     another program must be answered within 100 ms.
 *               4     The subscriber ends. The service still answers.
 *   end         5     The service ends with requests under way. No call hangs and
 *                     none reports success.
 *   waiters     6     65 requests wait in handlers. All are answered when the
 *                     handlers go on, and so is one more call.
 *
 * Result lines, from ringclient.c and cases.c:
 *   ringfull: running case <n>
 *   ringfull: case <n>: <what was seen>
 *   ringfull: PASS case <n>
 *   ringfull: FAIL case <n> <reason>
 *   ringfull: PASS all, or
 *   ringfull: FAIL <count> cases      (the last line)
 *   ringfull: FAIL <reason>           the test itself could not go on
 *
 * All handlers run as jobs of one thread. A job is only switched where it waits, so
 * the numbers below need no lock.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <errno.h>
#include <os/services/process.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <string.h>

#include <test_ringfull_service_server.h>

#ifndef RINGFULL_ARGUMENTS
#define RINGFULL_ARGUMENTS "5 flood"
#endif

#define __CLIENT_PATH      "/initfs/bin/ringclient.run"

// The numbers of "answer" that are checked for requests that come twice.
#define __NUMBERS          1024

// Events that are sent before other jobs of the service get a turn. One event takes
// far less than a millisecond, so a call waits only a moment for them.
#define __EVENTS_PER_TURN  16

// How long the handlers go on waiting after the last one came, and the time after
// which a handler gives up.
#define __RELEASE_DELAY_US 500000U
#define __HOLD_LIMIT_US    (60U * 1000000U)

enum __ServiceState {
    __SERVICE_RUNNING,
    __SERVICE_ENDING
};

enum __Gate {
    __GATE_CLOSED,
    __GATE_OPEN
};

static gracht_server_t*  g_server = NULL;

// Requests of "answer" get no answer in state ENDING. Other jobs still run while exit
// cleans up, so without this the service would answer some of them.
static enum __ServiceState g_state = __SERVICE_RUNNING;

static uint8_t           g_seen[__NUMBERS];
static uint32_t          g_answered = 0;
static uint32_t          g_repeated = 0;
static uint32_t          g_events = 0;
static uint32_t          g_step = 0;

// The handlers of "hold" that wait now, and the most at one time.
static uint32_t          g_waiting = 0;
static uint32_t          g_mostWaiting = 0;
static enum __Gate       g_gate = __GATE_CLOSED;
static struct usched_mtx g_gateLock;
static struct usched_cnd g_gateOpened;

void
test_ringfull_answer_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         number)
{
    if (number < __NUMBERS) {
        if (g_seen[number]) {
            g_repeated++;
        }
        g_seen[number] = 1;
    }
    if (g_state == __SERVICE_ENDING) {
        return;
    }

    if (test_ringfull_answer_response(message, number) != 0) {
        WARNING("ringfull: the answer to request %u was not sent: errno %i", number, errno);
        return;
    }
    g_answered++;
}

void
test_ringfull_state_invocation(
    _In_ struct gracht_message* message)
{
    if (test_ringfull_state_response(message, g_answered, g_repeated, g_events, g_mostWaiting, g_step) != 0) {
        WARNING("ringfull: the state was not sent: errno %i", errno);
    }
}

void
test_ringfull_set_step_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         step)
{
    _CRT_UNUSED(message);
    g_step = step;
}

void
test_ringfull_send_events_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         count)
{
    _CRT_UNUSED(message);

    for (uint32_t i = 0; i < count; i++) {
        if (test_ringfull_event_numbered_all(g_server, i) != 0) {
            WARNING("ringfull: event %u was not sent: errno %i", i, errno);
            return;
        }
        g_events++;
        if (g_events % __EVENTS_PER_TURN == 0) {
            usched_job_yield();
        }
    }
}

// Lets every handler of "hold" go on, also those that come later.
static void
__OpenGate(void)
{
    if (usched_job_sleep_us(__RELEASE_DELAY_US) != 0) {
        WARNING("ringfull: the handlers go on early: errno %i", errno);
    }
    usched_mtx_lock(&g_gateLock);
    g_gate = __GATE_OPEN;
    usched_cnd_notify_all(&g_gateOpened);
    usched_mtx_unlock(&g_gateLock);
}

static void
__WaitForGate(void)
{
    struct timespec until;

    if (usched_deadline_after_us(__HOLD_LIMIT_US, &until) != 0) {
        ERROR("ringfull: a handler got no deadline: errno %i", errno);
        return;
    }

    usched_mtx_lock(&g_gateLock);
    while (g_gate == __GATE_CLOSED) {
        if (usched_cnd_timedwait(&g_gateOpened, &g_gateLock, &until) != 0) {
            WARNING("ringfull: a handler gave up waiting: errno %i", errno);
            break;
        }
    }
    usched_mtx_unlock(&g_gateLock);
}

void
test_ringfull_hold_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         number,
    _In_ const uint32_t         releaseAt)
{
    g_waiting++;
    if (g_waiting > g_mostWaiting) {
        g_mostWaiting = g_waiting;
    }

    if (g_gate == __GATE_CLOSED && g_waiting == releaseAt) {
        __OpenGate();
    } else {
        __WaitForGate();
    }
    g_waiting--;

    if (test_ringfull_hold_response(message, number) != 0) {
        WARNING("ringfull: the answer to waiting request %u was not sent: errno %i", number, errno);
    }
}

void
test_ringfull_end_blocked_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         milliseconds)
{
    OSTimestamp_t deadline;
    oserr_t       oserr;
    _CRT_UNUSED(message);

    g_state = __SERVICE_ENDING;

    // OSSleep stops the thread and with it every job, also the one that reads the
    // messages. A sleep of usched would only stop this job.
    oserr = OSGetTime(OSTimeSource_MONOTONIC, &deadline);
    if (oserr == OS_EOK) {
        OSTimestampAddNsec(&deadline, &deadline, (int64_t)milliseconds * 1000000);
        oserr = OSSleep(&deadline, NULL);
    }
    if (oserr != OS_EOK) {
        ERROR("ringfull: the service could not stop for %u ms: %u", milliseconds, oserr);
    }
    NOTICE("ringfull: the service ends");
    exit(0);
}

static void
__StartClient(
    _In_ const char* group)
{
    OSProcessOptions_t* options;
    OSProcessIdentity_t identity;
    oserr_t             oserr;

    options = OSProcessOptionsNew();
    if (options == NULL) {
        ERROR("ringfull: FAIL allocating the options of the client program");
        return;
    }
    OSProcessOptionsSetArguments(options, group);

    oserr = OSProcessSpawn(__CLIENT_PATH, options, &identity);
    OSProcessOptionsDelete(options);
    if (oserr != OS_EOK) {
        ERROR("ringfull: FAIL starting %s: %u", __CLIENT_PATH, oserr);
    }
}

static void
__StartJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    char*         group = NULL;
    unsigned long seconds = strtoul(RINGFULL_ARGUMENTS, &group, 10);
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("ringfull: arguments \"%s\"", RINGFULL_ARGUMENTS);
    if (*group != ' ') {
        ERROR("ringfull: FAIL the arguments name no group");
        return;
    }
    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("ringfull: FAIL waiting %lu seconds: errno %i", seconds, errno);
        return;
    }
    __StartClient(group + 1);
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    g_server = startupOptions->Server;
    usched_mtx_init(&g_gateLock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_gateOpened);

    if (gracht_server_register_protocol(g_server, &test_ringfull_server_protocol) != 0) {
        ERROR("ringfull: FAIL registering the contract: errno %i", errno);
        return;
    }

    // ServiceInitialize must return quickly, so the start waits in its own job.
    if (usched_job_queue(__StartJob, NULL) == UUID_INVALID) {
        ERROR("ringfull: FAIL queueing the start job");
    }
}
