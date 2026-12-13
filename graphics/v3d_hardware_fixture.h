/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_HARDWARE_FIXTURE_H__
#define __GRAPHICS_V3D_HARDWARE_FIXTURE_H__

/**
 * Fixture of the host tests of the V3D hardware library
 * (modules/graphics/v3d/hardware). The real library runs on the register
 * model (v3d_model.h) and the host DMA model (dma_host.h), with the real
 * graphics core, the real SHM storage on the host SHM model and the real V3D
 * extension on top. The fixture plays the module: it creates the backend,
 * runs the timer until bring-up is done, creates the core and the extension,
 * and on each step does what the module's interrupt handler and timer job
 * do.
 *
 * The tests read the backend's private structures (private.h of the library)
 * where the public interface shows nothing, for example the job queue. They
 * say so where they do it.
 */
#include "dma_host.h"
#include "job_fixture.h"
#include "v3d_fixture.h"
#include "v3d_model.h"
#include <graphics/v3d_backend.h>

// The clock of the fixture starts at 1 s, and each step moves it 10 ms, the
// period of the module's timer.
#define V3D_HW_START_NS UINT64_C(1000000000)
#define V3D_HW_STEP_NS  UINT64_C(10000000)
// Limits of the fixture's core: 2 sessions, each with these.
#define V3D_HW_MAX_BUFFERS      8U
#define V3D_HW_MAX_JOBS         8U
#define V3D_HW_MAX_ACCESSES     8U
#define V3D_HW_MAX_BUFFER_BYTES (64U * 1024U)

/**
 * The fixture.
 * Model: The register model.
 * Dma: The host DMA context.
 * Setup: The setup given to GraphicsV3dBackendCreate.
 * Backend, Service, Extension: The library, the core and the extension.
 * Now: The fixture's clock, in nanoseconds.
 * Clients: Two clients, each with a session and two contexts.
 */
struct V3dHwFixture {
    struct V3dModel                Model;
    struct DMAContext*             Dma;
    struct GraphicsV3dBackendSetup Setup;
    struct GraphicsV3dBackend*     Backend;
    struct GraphicsService*        Service;
    struct GraphicsV3d*            Extension;
    uint64_t                       Now;
    struct GraphicsTestClient      Clients[2];
};

/**
 * @brief Set up the model, the DMA model and the setup of a backend, without
 *        creating it. The SHM model is reset.
 * @param gpu The GPU the model is.
 */
void
V3dHwPrepare(
    _Out_   struct V3dHwFixture* fixture,
    _In_    enum V3dModelGpu     gpu);

/**
 * @brief Create the backend and run the timer until bring-up is done.
 *        Failures abort the test.
 */
void
V3dHwCreateBackend(
    _InOut_ struct V3dHwFixture* fixture);

/**
 * @brief Prepare, create the backend, then the core, the extension and two
 *        clients. Failures abort the test.
 */
void
V3dHwStart(
    _Out_   struct V3dHwFixture* fixture,
    _In_    enum V3dModelGpu     gpu);

/**
 * @brief The part of V3dHwStart after V3dHwPrepare: create the backend, then
 *        the core and the extension with the limits of the setup, and two
 *        clients. A test that needs other limits changes fixture->Setup
 *        between the two calls. Failures abort the test.
 */
void
V3dHwStartPrepared(
    _InOut_ struct V3dHwFixture* fixture);

/**
 * @brief Destroy the core, the extension and the backend, and check that no
 *        DMA buffer, DMA mapping, device use or SHM storage is left.
 */
void
V3dHwStop(
    _InOut_ struct V3dHwFixture* fixture);

/**
 * @brief One step of the module: the model moves one tick, the interrupt
 *        handler collects the bits and the event handler hands them in, the
 *        clock moves 10 ms, the timer job runs core progress and the timer
 *        entry point.
 * @return The result of GraphicsServiceProgress.
 */
oserr_t
V3dHwStep(
    _InOut_ struct V3dHwFixture* fixture);

/** @brief Run steps, checking that each progress call succeeds. */
void
V3dHwSteps(
    _InOut_ struct V3dHwFixture* fixture,
    _In_    uint32_t             steps);

/** @brief Hand in what the model raised, without a tick or a timer call. */
void
V3dHwDeliver(
    _InOut_ struct V3dHwFixture* fixture);

/** @brief Submit a command list job for a client. @return The status. */
oserr_t
V3dHwSubmit(
    _InOut_ struct V3dHwFixture*            fixture,
    _In_    uint32_t                        client,
    _In_    const struct GraphicsV3dTestJob* job,
    _Out_   struct GraphicsObjectRef*       completionOut);

/** @brief The GPU address of a mapping of a client. */
uint32_t
V3dHwAddress(
    _In_    struct V3dHwFixture*            fixture,
    _In_    uint32_t                        client,
    _In_    const struct GraphicsObjectRef* mapping);

/**
 * @brief Run steps until a completion has ended, at most limit steps.
 * @return The job result. Aborts when the job has not ended.
 */
oserr_t
V3dHwWait(
    _InOut_ struct V3dHwFixture*            fixture,
    _In_    uint32_t                        client,
    _In_    const struct GraphicsObjectRef* completion,
    _In_    uint32_t                        limit);

/** @brief Number of job records in use (read from the private pool). */
uint32_t
V3dHwLiveJobs(
    _In_    const struct V3dHwFixture* fixture);

/** @brief Number of jobs in the queue (read from the private queue). */
uint32_t
V3dHwQueued(
    _In_    const struct V3dHwFixture* fixture);

/**
 * @brief The register writes of the binning start of a job, in the order the
 *        library must write them.
 * @param expected Room for 9 writes.
 * @return The number of writes.
 */
uint32_t
V3dHwBinningWrites(
    _In_    const struct GraphicsV3dHardwareJob* job,
    _Out_   struct V3dModelWrite*                expected);

/**
 * @brief The register writes of the render start of a job.
 * @param expected Room for 4 writes.
 * @return The number of writes.
 */
uint32_t
V3dHwRenderWrites(
    _In_    const struct GraphicsV3dHardwareJob* job,
    _Out_   struct V3dModelWrite*                expected);

/**
 * @brief The register writes of the programming after a power on, without
 *        the flush: fixed registers, MMU and interrupt masks.
 * @param expected Room for 12 writes.
 * @return The number of writes.
 */
uint32_t
V3dHwProgramWrites(
    _In_    const struct V3dHwFixture* fixture,
    _Out_   struct V3dModelWrite*      expected);

/**
 * @brief The register writes of one MMU flush: the cache flush, then the TLB
 *        clear with the control value the library reads back.
 * @param expected Room for 2 writes.
 * @return The number of writes.
 */
uint32_t
V3dHwFlushWrites(
    _Out_   struct V3dModelWrite* expected);

#endif
