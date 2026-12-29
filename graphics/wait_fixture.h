/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_WAIT_FIXTURE_H__
#define __GRAPHICS_WAIT_FIXTURE_H__
#include "job_fixture.h"
#include <ddk/graphics/wait.h>

/**
 * @brief Submit a fill that overwrites a whole buffer in context 0.
 * The job ends a few progress calls after delay ticks have passed. Setup
 * failures abort the test.
 * @return The completion of the job.
 */
struct GraphicsObjectRef
GraphicsTestFill(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         requestId,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         size,
    _In_    uint8_t                          value,
    _In_    uint32_t                         delay);

/**
 * @brief Register a completion wait whose answer is not known yet.
 * @return The wait index. A wait that is answered at once aborts the test.
 */
uint32_t
GraphicsTestWaitPending(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion,
    _In_    uint64_t                         deadline);

/**
 * @brief Register a buffer wait whose answer is not known yet.
 * @return The wait index. A wait that is answered at once aborts the test.
 */
uint32_t
GraphicsTestBufferWaitPending(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         deadline);

/** @brief Check that a wait is registered and not finished. */
void
GraphicsTestExpectPending(
    _In_    struct GraphicsService* service,
    _In_    uint32_t                waitIndex);

/**
 * @brief Take the answer of a finished wait and check every field. Then check
 *        that a second take finds nothing, so the answer is handed over once.
 */
void
GraphicsTestExpectAnswer(
    _In_    struct GraphicsService* service,
    _In_    uint32_t                waitIndex,
    _In_    enum GraphicsWaitTarget target,
    _In_    enum GraphicsWaitReply  reply,
    _In_    oserr_t                 status,
    _In_    oserr_t                 result);

/**
 * @brief Count the wait table entries in use, pending or finished.
 * Reads private state, because a leaked entry cannot be seen through the
 * public calls until the table is full.
 */
uint32_t
GraphicsTestUsedWaits(
    _In_    struct GraphicsService* service);

/**
 * @brief Find the index of a pending wait in the private wait table.
 * @return The lowest index of a pending wait. Aborts when there is none.
 */
uint32_t
GraphicsTestPendingWaitIndex(
    _In_    struct GraphicsService* service);

struct GraphicsJobSlot;
struct GraphicsBufferSlot;

/**
 * @brief Find the private job entry of a public completion, so a test can
 *        change state that no public call can reach. Aborts on a lookup error.
 */
struct GraphicsJobSlot*
GraphicsTestJobEntry(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion);

/** @brief Find the private buffer entry of a public buffer. Aborts on a lookup error. */
struct GraphicsBufferSlot*
GraphicsTestBufferEntry(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer);

/** @brief Advance until a completion has ended. Aborts after many ticks. */
void
GraphicsTestRunUntilEnded(
    _InOut_ struct GraphicsTestBackend*      backend,
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion);
#endif
