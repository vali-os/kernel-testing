/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_DOUBLE_H__
#define __GRAPHICS_V3D_DOUBLE_H__
#include "job_fixture.h"
#include <graphics/v3d.h>

/** Which V3D GPU the double reports. */
enum GraphicsV3dDoubleGpu {
    // V3D 4.2, the GPU of the Raspberry Pi 4.
    GraphicsV3dDoubleV42 = 1,
    // V3D 7.1, the GPU of the Raspberry Pi 5.
    GraphicsV3dDoubleV71
};

/**
 * A stand-in for V3D hardware behind the hardware interface of the V3D
 * library. It is not a GPU, and it is not the test backend: it runs no
 * command list and touches no buffer bytes. It reports the identity registers
 * of a real V3D, records what Prepare received, and ends each job a fixed
 * number of device ticks after Start.
 *
 * The double is the device of its core, like the backend of a V3D module.
 * It passes contexts, storage and GPU mappings on to the test backend in Test.
 * Its jobs use the switches and counters of Test.Execution:
 * - Tick is the device time. GraphicsTestAdvance moves it.
 * - FailPrepare, FailStart, PollError and Hang make a step fail or stall.
 *   Result, read at Prepare, is the result of the job.
 * - LiveJobs, PrepareCalls, StartCalls and CompletedJobs count the jobs.
 *   PrepareCalls counts only calls that reached the double, after every check
 *   of the library passed.
 *
 * Test: The test backend that the double passes work on to.
 * Gpu: Which identity ReadIdentity reports.
 * FailIdentity: ReadIdentity fails with OS_EDEVFAULT.
 * ListJobsOnly: The hardware interface states that only list jobs can run,
 *               as the hardware backend of the Raspberry Pi does. The double
 *               offers both job forms when this is false. It is read by
 *               GraphicsV3dDoubleHardware.
 * IdentityCalls: Number of ReadIdentity calls.
 * AddressShift: Added to every GPU address that Bind hands out, so a test can
 *               place mappings at the end of the 32-bit address space.
 * JobTicks: Device ticks from Start until a job ends. Each job reads it when
 *           it is prepared.
 * Prepared: The GPU addresses of the last Prepare call.
 * PreparedContext: The backend context of the last Prepare call.
 */
struct GraphicsV3dDouble {
    struct GraphicsTestBackend    Test;
    enum GraphicsV3dDoubleGpu     Gpu;
    bool                          FailIdentity;
    bool                          ListJobsOnly;
    uint32_t                      IdentityCalls;
    uint64_t                      AddressShift;
    uint32_t                      JobTicks;
    struct GraphicsV3dHardwareJob Prepared;
    void*                         PreparedContext;
};

/**
 * @brief The identity registers the double reports for a GPU.
 * The values are those of Mesa's drm-shim for V3D
 * (librt/mesa/src/broadcom/drm-shim/v3d_noop.c), which Mesa uses to run its
 * V3D driver without hardware.
 */
const struct GraphicsV3dIdentity*
GraphicsV3dDoubleIdentity(
    _In_    enum GraphicsV3dDoubleGpu gpu);

/** @brief The hardware interface of the double, for GraphicsV3dCreate. */
struct GraphicsV3dHardware
GraphicsV3dDoubleHardware(
    _In_    struct GraphicsV3dDouble* device);

/**
 * @brief The backend callbacks of the double, with the double as their device.
 * Contexts, GPU mappings and jobs are the double's. Storage is the table the
 * caller gives. It receives the double as its device argument. The caller
 * also sets Test.Storage, the table the test protocol reads buffers with.
 * @param device The double.
 * @param storage The storage callbacks of the core.
 */
struct GraphicsBackend
GraphicsV3dDoubleBackend(
    _In_    struct GraphicsV3dDouble*        device,
    _In_    const struct GraphicsStorageOps* storage);

/**
 * @brief Create a core of the V3D backend kind with the double as its device.
 * The limits are those of the test core: 2 sessions with 2 contexts, 4
 * buffers of at most 4096 bytes and 8192 bytes in all, 8 jobs, 4 accesses
 * and 2 dependencies per job.
 * @param device Zeroed double with Gpu set. JobTicks may be set too.
 * @param generation Nonzero service generation.
 * @param serviceOut Receives the core. Setup failures abort the test.
 */
void
GraphicsV3dDoubleCreateService(
    _InOut_ struct GraphicsV3dDouble* device,
    _In_    uint64_t                  generation,
    _Out_   struct GraphicsService**  serviceOut);

/**
 * @brief Create a core and its V3D extension. Setup failures abort the test.
 */
void
GraphicsV3dDoubleCreate(
    _InOut_ struct GraphicsV3dDouble* device,
    _In_    uint64_t                  generation,
    _Out_   struct GraphicsService**  serviceOut,
    _Out_   struct GraphicsV3d**      extensionOut);

/**
 * @brief Destroy the core and the extension, and check that no context,
 *        buffer, mapping or job of the double is left.
 */
void
GraphicsV3dDoubleDestroy(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsV3d*             extension,
    _In_    const struct GraphicsV3dDouble* device);
#endif
