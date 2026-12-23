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
 * Calls that the client programs of the ring full test share. See calls.h.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <internal/_syscalls.h>
#include <internal/_utils.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <string.h>

#include "calls.h"

// How often the service is looked up, and the time between two tries.
#define __LOOKUP_TRIES    50
#define __LOOKUP_DELAY_MS 100

// The time between two looks at an empty ring.
#define __POLL_MS         2

// When to stop reading: after this time without a message, once every request is
// done and while some are not.
#define __QUIET_DONE_MS   1000
#define __QUIET_LIMIT_MS  5000

// The longest time to read. A service that sends an answer again and again would keep the
// reading going without an end.
#define __READ_LIMIT_MS   30000

static uuid_t g_service = UUID_INVALID;

uint64_t
RingTestNow(void)
{
    OSTimestamp_t time;
    oserr_t       oserr;

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (oserr != OS_EOK) {
        ERROR("ringfull: FAIL reading the clock: %u", oserr);
        exit(-1);
    }
    return ((uint64_t)time.Seconds * 1000U) + ((uint64_t)time.Nanoseconds / 1000000U);
}

void
RingTestSleep(
    _In_ unsigned int milliseconds)
{
    if (usched_job_sleep_us((uint64_t)milliseconds * 1000U) != 0) {
        WARNING("ringfull: a sleep of %u ms ended early: errno %i", milliseconds, errno);
    }
}

oserr_t
RingTestFindService(void)
{
    oserr_t oserr = OS_ENOENT;

    for (int i = 0; i < __LOOKUP_TRIES; i++) {
        oserr = Syscall_HandleLookup(RING_TEST_PATH, &g_service);
        if (oserr == OS_EOK) {
            return OS_EOK;
        }
        RingTestSleep(__LOOKUP_DELAY_MS);
    }
    ERROR("ringfull: %s was not found: %u", RING_TEST_PATH, oserr);
    return oserr;
}

void
RingTestMessage(
    _Out_ struct vali_link_message* message)
{
    *message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(g_service);
}

gracht_client_t*
RingTestClientCreate(void)
{
    gracht_client_configuration_t config;
    struct gracht_link_vali*      link;
    gracht_client_t*              client;

    if (gracht_link_vali_create(&link) != 0) {
        ERROR("ringfull: creating a link failed: errno %i", errno);
        return NULL;
    }

    gracht_client_configuration_init(&config);
    gracht_client_configuration_set_link(&config, (struct gracht_link*)link);
    if (gracht_client_create(&config, &client) != 0) {
        ERROR("ringfull: creating a client failed: errno %i", errno);
        return NULL;
    }
    if (gracht_client_connect(client) != 0) {
        ERROR("ringfull: connecting a client failed: errno %i", errno);
        gracht_client_shutdown(client);
        return NULL;
    }
    return client;
}

// Gives up a request that has no result. A late answer to it is dropped.
static void
__Abandon(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    if (gracht_client_abandon(client, context) != 0) {
        WARNING("ringfull: request %u could not be given up: errno %i", context->message_id, errno);
    }
}

static oserr_t
__CallState(
    _In_  uint32_t              limitMs,
    _Out_ struct RingTestState* state)
{
    gracht_client_t*         client = GetGrachtClient();
    struct vali_link_message msg;
    int                      status;

    RingTestMessage(&msg);
    if (test_ringfull_state(client, &msg.base) != 0) {
        return OS_ECONNABORTED;
    }

    if (gracht_client_await_timeout(client, &msg.base, GRACHT_AWAIT_ASYNC, limitMs) != 0) {
        oserr_t oserr = errno == ETIMEDOUT ? OS_ETIMEOUT : OS_ECONNABORTED;

        __Abandon(client, &msg.base);
        return oserr;
    }

    status = test_ringfull_state_result(
        client,
        &msg.base,
        &state->Answered,
        &state->Repeated,
        &state->Events,
        &state->Waiting,
        &state->Step
    );
    return status == 0 ? OS_EOK : OS_ECONNABORTED;
}

oserr_t
RingTestGetState(
    _In_  uint32_t              limitMs,
    _Out_ struct RingTestState* state,
    _Out_ unsigned int*         tookMs)
{
    uint64_t start = RingTestNow();
    oserr_t  oserr;

    memset(state, 0, sizeof(*state));
    oserr = __CallState(limitMs, state);
    *tookMs = (unsigned int)(RingTestNow() - start);
    return oserr;
}

oserr_t
RingTestSetStep(
    _In_ enum RingTestStep step)
{
    struct vali_link_message msg;

    RingTestMessage(&msg);
    if (test_ringfull_set_step(GetGrachtClient(), &msg.base, (uint32_t)step) != 0) {
        ERROR("ringfull: step %i could not be sent: errno %i", (int)step, errno);
        return OS_ECONNABORTED;
    }
    return OS_EOK;
}

// Finds the request that the last message was for. The most likely one is the next in
// order, so the search starts there. Returns -1 when no request changed.
static int
__FindDone(
    _In_ gracht_client_t*          client,
    _In_ struct vali_link_message* messages,
    _In_ const uint8_t*            done,
    _In_ int                       count,
    _In_ int                       next)
{
    for (int i = 0; i < count; i++) {
        int index = (next + i) % count;

        if (!done[index] && gracht_client_get_status(client, &messages[index].base) != GRACHT_MESSAGE_INPROGRESS) {
            return index;
        }
    }
    return -1;
}

// Takes the result of one request and counts it.
static void
__TakeResult(
    _In_ gracht_client_t*          client,
    _In_ struct vali_link_message* messages,
    _In_ int                       index,
    _In_ RingTestResultFn          resultFn,
    _In_ struct RingTestAnswers*   answers)
{
    uint32_t number = 0;

    if (resultFn(client, &messages[index].base, &number) != 0) {
        answers->Failed++;
    } else if (number != (uint32_t)index) {
        answers->Wrong++;
    } else {
        answers->Read++;
    }
}

void
RingTestReadAnswers(
    _In_  gracht_client_t*          client,
    _In_  struct vali_link_message* messages,
    _In_  int                       count,
    _In_  RingTestResultFn          resultFn,
    _Out_ struct RingTestAnswers*   answers)
{
    uint8_t  done[RING_TEST_REQUESTS] = { 0 };
    int      doneCount = 0;
    int      next = 0;
    uint64_t start = RingTestNow();
    uint64_t last = start;

    memset(answers, 0, sizeof(*answers));
    while (RingTestNow() - start < __READ_LIMIT_MS) {
        // Without flags the call reads one message and does not wait.
        if (gracht_client_wait_message(client, NULL, 0) == 0) {
            int index = __FindDone(client, messages, done, count, next);

            last = RingTestNow();
            if (index < 0) {
                answers->Broken++;
                continue;
            }
            if (index != next) {
                answers->OutOfOrder++;
            }
            __TakeResult(client, messages, index, resultFn, answers);
            done[index] = 1;
            doneCount++;
            next = (index + 1) % count;
        } else if (errno == ENODATA) {
            uint64_t quiet = RingTestNow() - last;

            if (quiet >= (doneCount == count ? __QUIET_DONE_MS : __QUIET_LIMIT_MS)) {
                return;
            }
            RingTestSleep(__POLL_MS);
        } else {
            // ENOENT: the request of this answer has its result already.
            if (errno == ENOENT) {
                answers->Repeated++;
            } else {
                answers->Broken++;
            }
            last = RingTestNow();
        }
    }
}
