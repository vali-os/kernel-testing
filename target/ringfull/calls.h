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
 * Calls that the client programs of the ring full test share (ringclient.c,
 * cases.c). See ringfull.c for the test.
 */

#ifndef __RINGFULL_CALLS_H__
#define __RINGFULL_CALLS_H__

#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <os/osdefs.h>

#include <test_ringfull_service_client.h>

// The path of ringfull.yaml.
#define RING_TEST_PATH "/service/ringfull"

// How many of the test's messages fill a ring. A ring holds 16344 bytes (16 KiB
// without its header). A message with one number takes 40: 8 for its length, 16 for
// the context that the kernel adds, 12 for the Gracht header and 4 for the number.
#define RING_TEST_CAPACITY 408

// The most requests a program of the test has under way with one client.
#define RING_TEST_REQUESTS 600

// The values of set_step.
enum RingTestStep {
    RING_TEST_STEP_NONE,
    RING_TEST_STEP_SUBSCRIBED, // The subscriber gets events from now on.
    RING_TEST_STEP_READING,    // The client of case 2 starts to read its answers.
    RING_TEST_STEP_END         // The subscriber must end.
};

// The answer of the call "state". See ringfull.gr.
struct RingTestState {
    uint32_t Answered;
    uint32_t Repeated;
    uint32_t Events;
    uint32_t Waiting;
    uint32_t Step;
};

// Takes the answer of one request, such as test_ringfull_answer_result.
typedef int (*RingTestResultFn)(
    gracht_client_t*,
    struct gracht_message_context*,
    uint32_t*);

// What RingTestReadAnswers found.
struct RingTestAnswers {
    int Read;       // Requests that were answered with the right number.
    int Wrong;      // Requests that were answered with another number.
    int Failed;     // Requests that ended with an error.
    int Repeated;   // Answers to a request that was already done.
    int OutOfOrder; // Answers that came before the answer to an earlier request.
    int Broken;     // Messages that could not be read.
};

/**
 * @brief Reads the monotonic clock.
 *
 * @return The time in milliseconds. A clock that cannot be read ends the program.
 */
extern uint64_t
RingTestNow(void);

/**
 * @brief Lets the calling job sleep. Other jobs of the program run meanwhile.
 *
 * @param milliseconds How long to sleep.
 */
extern void
RingTestSleep(
    _In_ unsigned int milliseconds);

/**
 * @brief Looks up the service of the test. Waits a few seconds for it. Must work
 * before any other function of this file sends a message.
 *
 * @return OS_EOK, or the error of the last try.
 */
extern oserr_t
RingTestFindService(void);

/**
 * @brief Prepares a message to the service.
 *
 * @param message Message to fill in. It must stay valid until its answer was read.
 */
extern void
RingTestMessage(
    _Out_ struct vali_link_message* message);

/**
 * @brief Creates a client with a ring of its own. No job reads that ring, so the
 * messages for the client stay in it until the caller reads them.
 *
 * @return The client, or NULL. It is freed with gracht_client_shutdown.
 */
extern gracht_client_t*
RingTestClientCreate(void);

/**
 * @brief Asks the service for its state and waits for the answer. It uses the
 * client of the runtime, whose ring a job of the start-up code reads.
 *
 * @param limitMs How long to wait for the answer.
 * @param state Receives the answer.
 * @param tookMs Receives how long the call took, also when it failed.
 * @return OS_EOK. OS_ETIMEOUT when no answer came. OS_ECONNABORTED when the
 *         request could not be sent or ended with an error.
 */
extern oserr_t
RingTestGetState(
    _In_  uint32_t              limitMs,
    _Out_ struct RingTestState* state,
    _Out_ unsigned int*         tookMs);

/**
 * @brief Tells the service the next step. The call has no answer.
 *
 * @param step The step to set.
 * @return OS_EOK, or OS_ECONNABORTED when the message could not be sent.
 */
extern oserr_t
RingTestSetStep(
    _In_ enum RingTestStep step);

/**
 * @brief Reads the answers of many requests, one message after the other. It stops
 * one second after the last answer, so an answer that comes twice is seen. It also
 * stops when no message came for five seconds, and after 30 seconds in any case.
 *
 * @param client Client that sent the requests. No other job may read it.
 * @param messages The requests, in the order they were sent. Request i has the
 *                 number i.
 * @param count Number of requests. At most RING_TEST_REQUESTS.
 * @param resultFn Reads the answer of one request, such as test_ringfull_answer_result.
 * @param answers Receives what was found.
 */
extern void
RingTestReadAnswers(
    _In_  gracht_client_t*          client,
    _In_  struct vali_link_message* messages,
    _In_  int                       count,
    _In_  RingTestResultFn          resultFn,
    _Out_ struct RingTestAnswers*   answers);

#endif //!__RINGFULL_CALLS_H__
