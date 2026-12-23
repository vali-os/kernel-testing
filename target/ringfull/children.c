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
 * The programs that ringclient starts next to the one that runs the cases. See
 * children.h.
 */

#include <ddk/utils.h>
#include <errno.h>

#include "calls.h"
#include "children.h"

// The client of case 1 has at most this many requests in the service at one time. It
// must stay below the 64 receive buffers of a service, as case 6 is about those.
#define __BATCH               32

// How long the service gets to answer one batch, and one call for its state.
#define __BATCH_LIMIT_MS      10000
#define __CALL_LIMIT_MS       5000
#define __BATCH_POLL_MS       5

// How long the client of case 2 leaves its answers unread.
#define __UNREAD_MS           2000

// How often the subscriber looks for the end, how long it stays when the service does
// not answer, and the longest time it runs.
#define __SUBSCRIBER_POLL_MS  100
#define __SUBSCRIBER_STAY_MS  20000
#define __SUBSCRIBER_LIMIT_MS 120000

// Case 5: requests that wait in handlers, how long the service stops before it ends,
// and the time without an answer after which it counts as stopped.
#define __HELD                10
#define __HELD_LIMIT_MS       10000
#define __BLOCK_MS            5000
#define __BLOCKED_AFTER_MS    500
#define __BLOCKED_TRIES       10

// Case 5: the time limit of the wait for all requests, and the time in which the wait
// must have returned.
#define __END_LIMIT_MS        15000
#define __END_RETURN_MS       20000

static struct vali_link_message g_messages[RING_TEST_REQUESTS];

// Waits until the service has sent that many answers.
static oserr_t
__WaitForAnswers(
    _In_ uint32_t count)
{
    struct RingTestState state;
    unsigned int         tookMs;
    uint64_t             start = RingTestNow();
    oserr_t              oserr;

    for (;;) {
        oserr = RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs);
        if (oserr != OS_EOK) {
            NOTICE("ringfull: case 1: the service did not answer the client for %u ms: %u", tookMs, oserr);
            return oserr;
        }
        if (state.Answered >= count) {
            return OS_EOK;
        }
        if (RingTestNow() - start >= __BATCH_LIMIT_MS) {
            NOTICE("ringfull: case 1: the service sent %u of %u answers", state.Answered, count);
            return OS_ETIMEOUT;
        }
        RingTestSleep(__BATCH_POLL_MS);
    }
}

// Sends the numbered requests in batches. sentOut receives how many were sent.
static oserr_t
__SendRequests(
    _In_  gracht_client_t* client,
    _Out_ int*             sentOut)
{
    oserr_t oserr;

    *sentOut = 0;
    for (int i = 0; i < RING_TEST_REQUESTS; i++) {
        RingTestMessage(&g_messages[i]);
        if (test_ringfull_answer(client, &g_messages[i].base, (uint32_t)i) != 0) {
            NOTICE("ringfull: case 1: request %i could not be sent: errno %i", i, errno);
            return OS_ECONNABORTED;
        }
        (*sentOut)++;
        if (*sentOut % __BATCH == 0 || *sentOut == RING_TEST_REQUESTS) {
            oserr = __WaitForAnswers((uint32_t)*sentOut);
            if (oserr != OS_EOK) {
                return oserr;
            }
        }
    }
    return OS_EOK;
}

int
RingTestFloodMain(void)
{
    struct RingTestAnswers answers;
    gracht_client_t*       client = RingTestClientCreate();
    int                    sent;
    int                    result = 0;
    oserr_t                oserr;

    if (client == NULL || RingTestFindService() != OS_EOK) {
        return RING_TEST_EXIT_FIRST_FAILED | RING_TEST_EXIT_SECOND_FAILED;
    }

    oserr = __SendRequests(client, &sent);
    NOTICE("ringfull: case 1: %i requests sent, a ring holds %i answers", sent, RING_TEST_CAPACITY);
    if (oserr != OS_EOK) {
        result |= RING_TEST_EXIT_FIRST_FAILED;
    }
    RingTestSleep(__UNREAD_MS);

    // The service may not read this message until the answers are read.
    if (RingTestSetStep(RING_TEST_STEP_READING) != OS_EOK) {
        result |= RING_TEST_EXIT_FIRST_FAILED;
    }
    NOTICE("ringfull: running case 2");
    RingTestReadAnswers(client, g_messages, sent, test_ringfull_answer_result, &answers);
    // One line, as the kernel can drop the next one when the log is busy.
    NOTICE("ringfull: case 2: of %i requests %i were answered, %i failed, %i got a wrong number, "
           "%i answers came again, %i out of order, %i messages were broken",
           sent, answers.Read, answers.Failed, answers.Wrong, answers.Repeated, answers.OutOfOrder, answers.Broken);
    if (sent != RING_TEST_REQUESTS || answers.Read != sent || answers.Repeated != 0 ||
        answers.OutOfOrder != 0 || answers.Broken != 0) {
        result |= RING_TEST_EXIT_SECOND_FAILED;
    }
    gracht_client_shutdown(client);
    return result;
}

int
RingTestSubscriberMain(void)
{
    struct vali_link_message message;
    struct RingTestState     state;
    gracht_client_t*         client = RingTestClientCreate();
    unsigned int             tookMs;
    uint64_t                 start = RingTestNow();
    oserr_t                  oserr;

    if (client == NULL || RingTestFindService() != OS_EOK) {
        return RING_TEST_EXIT_FIRST_FAILED | RING_TEST_EXIT_SECOND_FAILED;
    }

    // The service reads its messages in order, so it has added the subscriber when
    // it sees the step.
    RingTestMessage(&message);
    if (test_ringfull_subscribe(client, &message.base) != 0) {
        ERROR("ringfull: case 3: subscribing failed: errno %i", errno);
        return RING_TEST_EXIT_FIRST_FAILED | RING_TEST_EXIT_SECOND_FAILED;
    }
    if (RingTestSetStep(RING_TEST_STEP_SUBSCRIBED) != OS_EOK) {
        return RING_TEST_EXIT_FIRST_FAILED | RING_TEST_EXIT_SECOND_FAILED;
    }

    do {
        RingTestSleep(__SUBSCRIBER_POLL_MS);
        oserr = RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs);
        if (oserr != OS_EOK) {
            // Stay for a while, so the other program sees what the service does while
            // the ring is full.
            NOTICE("ringfull: case 3: the service did not answer the subscriber for %u ms: %u", tookMs, oserr);
            RingTestSleep(__SUBSCRIBER_STAY_MS);
            break;
        }
    } while (state.Step != RING_TEST_STEP_END && RingTestNow() - start < __SUBSCRIBER_LIMIT_MS);

    NOTICE("ringfull: the subscriber ends");
    gracht_client_shutdown(client);
    return 0;
}

// Has __HELD requests wait in handlers of the service, and then stops the service.
// Returns once it is stopped.
static oserr_t
__StopService(
    _In_ gracht_client_t*          client,
    _In_ struct vali_link_message* held)
{
    struct RingTestState     state = { 0 };
    struct vali_link_message message;
    unsigned int             tookMs;
    uint64_t                 start = RingTestNow();
    oserr_t                  oserr;

    for (int i = 0; i < __HELD; i++) {
        RingTestMessage(&held[i]);
        if (test_ringfull_hold(client, &held[i].base, (uint32_t)i, 0) != 0) {
            ERROR("ringfull: case 5: request %i to wait could not be sent: errno %i", i, errno);
            return OS_ECONNABORTED;
        }
    }
    while (state.Waiting < __HELD) {
        oserr = RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs);
        if (oserr != OS_EOK || RingTestNow() - start >= __HELD_LIMIT_MS) {
            ERROR("ringfull: case 5: %u of %i requests wait: %u", state.Waiting, __HELD, oserr);
            return OS_ETIMEOUT;
        }
    }

    RingTestMessage(&message);
    if (test_ringfull_end_blocked(client, &message.base, __BLOCK_MS) != 0) {
        ERROR("ringfull: case 5: the request to end could not be sent: errno %i", errno);
        return OS_ECONNABORTED;
    }
    for (int i = 0; i < __BLOCKED_TRIES; i++) {
        if (RingTestGetState(__BLOCKED_AFTER_MS, &state, &tookMs) == OS_ETIMEOUT) {
            return OS_EOK;
        }
    }
    ERROR("ringfull: case 5: the service did not stop");
    return OS_EBUSY;
}

// Counts the requests that report success, and gives up all of them.
static int
__CountSucceeded(
    _In_ gracht_client_t*          client,
    _In_ struct vali_link_message* messages,
    _In_ int                       count)
{
    int succeeded = 0;

    for (int i = 0; i < count; i++) {
        if (gracht_client_get_status(client, &messages[i].base) == GRACHT_MESSAGE_COMPLETED) {
            succeeded++;
        }
        if (gracht_client_abandon(client, &messages[i].base) != 0) {
            WARNING("ringfull: case 5: request %i could not be given up: errno %i", i, errno);
        }
    }
    return succeeded;
}

int
RingTestEndMain(void)
{
    static struct gracht_message_context* contexts[__HELD + RING_TEST_REQUESTS];
    struct vali_link_message              held[__HELD];
    struct RingTestState                  state;
    gracht_client_t*                      client = RingTestClientCreate();
    unsigned int                          tookMs;
    uint64_t                              start;
    int                                   count = 0;
    int                                   sent = 0;
    int                                   succeeded;
    int                                   status;
    int                                   error;

    if (client == NULL || RingTestFindService() != OS_EOK || __StopService(client, held) != OS_EOK) {
        return RING_TEST_EXIT_FIRST_FAILED;
    }

    // A request that is refused has ended with an error.
    start = RingTestNow();
    while (sent < RING_TEST_REQUESTS) {
        RingTestMessage(&g_messages[sent]);
        if (test_ringfull_answer(client, &g_messages[sent].base, (uint32_t)sent) != 0) {
            NOTICE("ringfull: case 5: request %i was refused: errno %i", sent, errno);
            break;
        }
        sent++;
    }
    NOTICE("ringfull: case 5: %i requests wait and %i were sent in %u ms, a ring holds %i",
           __HELD, sent, (unsigned int)(RingTestNow() - start), RING_TEST_CAPACITY);

    for (int i = 0; i < __HELD; i++) {
        contexts[count++] = &held[i].base;
    }
    for (int i = 0; i < sent; i++) {
        contexts[count++] = &g_messages[i].base;
    }

    // No job reads this client, so the wait reads it itself.
    start = RingTestNow();
    status = gracht_client_await_multiple_timeout(client, contexts, count, GRACHT_AWAIT_ALL, __END_LIMIT_MS);
    error = errno;
    tookMs = (unsigned int)(RingTestNow() - start);
    NOTICE("ringfull: case 5: the wait for %i requests returned %i after %u ms, errno %i",
           count, status, tookMs, status != 0 ? error : 0);
    if (tookMs > __END_RETURN_MS) {
        ERROR("ringfull: case 5: the wait took too long");
        return RING_TEST_EXIT_FIRST_FAILED;
    }

    succeeded = __CountSucceeded(client, held, __HELD) +
                __CountSucceeded(client, g_messages, sent);
    if (RingTestGetState(__CALL_LIMIT_MS, &state, &tookMs) == OS_EOK) {
        ERROR("ringfull: case 5: the service still answers");
        return RING_TEST_EXIT_FIRST_FAILED;
    }
    NOTICE("ringfull: case 5: %i requests report success, the next call failed after %u ms", succeeded, tookMs);
    gracht_client_shutdown(client);

    if (sent < RING_TEST_CAPACITY - __BLOCKED_TRIES) {
        ERROR("ringfull: case 5: the ring of the service was not filled");
        return RING_TEST_EXIT_FIRST_FAILED;
    }
    return succeeded == 0 ? 0 : RING_TEST_EXIT_FIRST_FAILED;
}
