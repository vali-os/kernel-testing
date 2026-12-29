/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_JOB_FIXTURE_H__
#define __GRAPHICS_JOB_FIXTURE_H__
#include "backend.h"
#include <ddk/graphics/mapping.h>

// Room in a test job's lists. Larger than the test limits, so tests can also
// build requests that go over them.
#define GRAPHICS_TEST_JOB_ENTRIES 8U

/** One authenticated client with an open session and two contexts. */
struct GraphicsTestClient {
    struct GraphicsCaller     Caller;
    struct GraphicsSessionRef Session;
    struct GraphicsObjectRef  Contexts[2];
};

/** A job request together with the arrays it points to. Do not copy it. */
struct GraphicsTestJob {
    struct GraphicsJobAccess  Accesses[GRAPHICS_TEST_JOB_ENTRIES];
    struct GraphicsObjectRef  Dependencies[GRAPHICS_TEST_JOB_ENTRIES];
    struct GraphicsJobRequest Request;
};

/**
 * @brief Open a session for a new caller and create two contexts in it.
 * @param service Test core.
 * @param identity Nonzero principal. The endpoint is identity * 10.
 * @param clientOut Receives the client. Setup failures abort the test.
 */
void
GraphicsTestOpenClient(
    _In_    struct GraphicsService*    service,
    _In_    uint64_t                   identity,
    _Out_   struct GraphicsTestClient* clientOut);

/** @brief Create a buffer and fill it with value through a CPU write. */
struct GraphicsObjectRef
GraphicsTestCreateBuffer(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId,
    _In_    uint64_t                         size,
    _In_    uint8_t                          value);

/** @brief Map a buffer. Setup failures abort the test. */
struct GraphicsObjectRef
GraphicsTestMapBuffer(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId,
    _In_    const struct GraphicsObjectRef*  buffer);

/** @brief Start an empty job request with an ID and a context. */
void
GraphicsTestJobInit(
    _Out_   struct GraphicsTestJob*         job,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context);

/** @brief Append one access to a job request. */
void
GraphicsTestJobAccess(
    _InOut_ struct GraphicsTestJob*         job,
    _In_    const struct GraphicsObjectRef* object,
    _In_    enum GraphicsAccessMode         mode);

/** @brief Append one completion dependency to a job request. */
void
GraphicsTestJobDepend(
    _InOut_ struct GraphicsTestJob*         job,
    _In_    const struct GraphicsObjectRef* completion);

/**
 * @brief Submit a job as a test copy of length bytes from access 0 at offset 0
 *        to access 1 at offset 0.
 * @return The admission status.
 */
oserr_t
GraphicsTestSubmitJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsTestJob*    job,
    _In_    uint64_t                         length,
    _In_    uint32_t                         delay,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Submit a job as a test fill of length bytes at offset 0 of access 0.
 * @return The admission status.
 */
oserr_t
GraphicsTestSubmitFillJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsTestJob*    job,
    _In_    uint64_t                         length,
    _In_    uint8_t                          value,
    _In_    uint32_t                         delay,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Submit a job as an ordering-only test job that touches no bytes.
 * @return The admission status.
 */
oserr_t
GraphicsTestSubmitOrderJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsTestJob*    job,
    _In_    uint32_t                         delay,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Poll a completion and check the status and the job result.
 * @param expectedResult Checked only when expectedStatus is OS_EOK.
 */
void
GraphicsTestExpectCompletion(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion,
    _In_    oserr_t                          expectedStatus,
    _In_    oserr_t                          expectedResult);

/** @brief Read length bytes from the start of a buffer and check every byte. */
void
GraphicsTestExpectBytes(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         length,
    _In_    uint8_t                          value);

/** @brief Read the number of jobs a buffer has accepted and not finished. */
uint32_t
GraphicsTestPendingUses(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer);

/** @brief Read how many accepted, unfinished jobs a context counts. */
uint32_t
GraphicsTestContextJobs(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  context);

/** @brief Read how many accepted, unfinished jobs a mapping counts. */
uint32_t
GraphicsTestMappingJobs(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  mapping);

/**
 * @brief Count the free fences of the core's pool. Takes every free fence and
 *        then gives them all back, so the pool is unchanged afterwards.
 */
uint32_t
GraphicsTestFreeFences(
    _In_    struct GraphicsService* service);

/** @brief Destroy the core and check that every backend object is gone. */
void
GraphicsTestDestroy(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsTestBackend* backend);
#endif
