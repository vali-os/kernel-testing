/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_TEST_BACKEND_H__
#define __GRAPHICS_TEST_BACKEND_H__
#include <ddk/graphics/job.h>
#include "handle_host.h"

/** Allocation counters and failures, independent of already accepted work. */
struct GraphicsTestMemory {
    uint32_t LiveBuffers;
    uint32_t CreateCalls;
    bool FailCreate;
    bool BusyDestroy;
    bool FailBegin;
    bool FailEnd;
    uint32_t ActiveCpu;
    uint32_t BeginCalls;
    uint32_t EndCalls;
};

// Number of resolved accesses the test backend keeps from the last Prepare.
#define GRAPHICS_TEST_RECORDED_ACCESSES 8U

/**
 * Deterministic execution time and separate preparation/start/poll failures.
 * Prepared and PreparedCount hold the resolved accesses that the last Prepare
 * call received, in the order it received them, so tests can check what the
 * core hands to a typed extension.
 */
struct GraphicsTestExecution {
    uint64_t Tick;
    uint32_t LiveJobs;
    uint32_t PrepareCalls;
    uint32_t StartCalls;
    uint32_t CompletedJobs;
    bool FailPrepare;
    bool FailStart;
    bool PollError;
    bool Hang;
    oserr_t Result;
    uint32_t PreparedCount;
    struct GraphicsResolvedAccess Prepared[GRAPHICS_TEST_RECORDED_ACCESSES];
};

// Upper bound on bound test mappings. A buffer has at most one mapping, so
// this is enough for one session at GRAPHICS_MAX_BUFFERS. The usual test core
// allows 2 sessions with 4 buffers each.
#define GRAPHICS_TEST_MAX_MAPPINGS GRAPHICS_MAX_BUFFERS
// Mappings start and end on page boundaries.
#define GRAPHICS_TEST_GPU_PAGE UINT64_C(0x1000)
// V3D uses 32-bit GPU addresses, so every mapping must end at or below 4 GiB.
#define GRAPHICS_TEST_GPU_LIMIT UINT64_C(0x100000000)

enum GraphicsTestMappingState {
    GraphicsTestMappingFree,
    GraphicsTestMappingBound
};

/** One GPU address range handed out by Bind. It stays reserved until Unbind succeeds. */
struct GraphicsTestMapping {
    enum GraphicsTestMappingState State;
    uint64_t Address;
    // Reserved bytes, rounded up to whole pages.
    uint64_t Length;
    // Storage passed to Bind. Unbind checks that the core passes the same one.
    void* Storage;
};

/**
 * Deterministic GPU address space with failure controls. Addresses are nonzero,
 * page aligned and end at or below 4 GiB, as V3D uses 32-bit GPU addresses.
 * Bind takes the lowest free range, so a range is reused only after Unbind.
 * Disabled creates the core without memory callbacks.
 */
struct GraphicsTestGpuMemory {
    bool Disabled;
    bool FailBind;
    bool FailUnbind;
    uint32_t BindCalls;
    uint32_t UnbindCalls;
    uint32_t LiveMappings;
    struct GraphicsTestMapping Mappings[GRAPHICS_TEST_MAX_MAPPINGS];
};

/**
 * Failure controls and counters for a software test device.
 * Now: The test clock. Monotonic time in nanoseconds that GraphicsTestAdvance
 *      passes to progress. Only tests move it. It is separate from the device
 *      ticks in Execution, so a test can move one without the other.
 */
struct GraphicsTestBackend {
    uint64_t Now;
    uint32_t LiveContexts;
    uint32_t CreateCalls;
    uint32_t DestroyCalls;
    bool FailCreate;
    bool BusyDestroy;
    struct GraphicsTestMemory Memory;
    struct GraphicsTestExecution Execution;
    struct GraphicsTestGpuMemory Gpu;
    const struct GraphicsStorageOps* Storage;
};

/**
 * @brief Create a test core with small limits that tests can exhaust cheaply.
 * @param backend Zero-initialized test state, valid through core destruction.
 * @param generation Nonzero service-instance generation.
 * @param serviceOut Receives the service on success.
 * @return Core initialization result.
 */
oserr_t
GraphicsTestCreate(
    _InOut_ struct GraphicsTestBackend* backend,
    _In_    uint64_t                    generation,
    _Out_   struct GraphicsService**    serviceOut);

/**
 * @brief Create a test core with chosen limits, for tests of the limits
 *        themselves. Contexts and the backend are those of GraphicsTestCreate.
 * @param backend Zero-initialized test state, valid through core destruction.
 * @param generation Nonzero service-instance generation.
 * @param maxSessions Number of sessions of the core.
 * @param limits Resource limits of every session.
 * @param serviceOut Receives the service on success.
 * @return Core initialization result. OS_EINVALPARAMS for limits that the
 *         core refuses.
 */
oserr_t
GraphicsTestCreateWithLimits(
    _InOut_ struct GraphicsTestBackend*          backend,
    _In_    uint64_t                             generation,
    _In_    uint32_t                             maxSessions,
    _In_    const struct GraphicsResourceLimits* limits,
    _Out_   struct GraphicsService**             serviceOut);
// Longest test copy. The copy job moves bytes through a buffer of this size.
#define GRAPHICS_TEST_MAX_COPY 4096U

/**
 * Typed test fill, copied by Prepare. The job has exactly one access, with mode
 * Write or Overwrite, and sets Length bytes at Offset to Value. Overwrite must
 * cover the whole buffer.
 */
struct GraphicsTestFill {
    uint32_t Value;
    uint32_t DelayTicks;
    uint64_t Offset;
    uint64_t Length;
};

/**
 * Typed test copy, copied by Prepare. Access 0 is the source and must be Read.
 * Access 1 is the destination and must be Write or Overwrite. Overwrite must
 * cover the whole destination. Further accesses are only tracked for ordering.
 * Length is at most GRAPHICS_TEST_MAX_COPY. The job reads the source first and
 * writes the destination after, so source and destination may be the same
 * storage, also with overlapping ranges.
 */
struct GraphicsTestCopy {
    uint32_t DelayTicks;
    uint64_t SourceOffset;
    uint64_t DestinationOffset;
    uint64_t Length;
};

/**
 * Typed test job that touches no bytes. It may name any accesses with any
 * modes, and only takes part in ordering. Tests use it to hold reader or writer
 * entries without needing a destination buffer.
 */
struct GraphicsTestOrder {
    uint32_t DelayTicks;
};

// The V3D double in v3d_double.c uses these contexts too.
extern const struct GraphicsContextOps g_graphicsTestContexts;
extern const struct GraphicsStorageOps g_graphicsTestStorage;
extern const struct GraphicsJobOps g_graphicsTestJobs;
extern const struct GraphicsMemoryOps g_graphicsTestMemory;

/**
 * @brief Submit a typed test fill through the common admission path.
 * @param service Test core on its serialized executor.
 * @param caller Authenticated caller.
 * @param session Active session.
 * @param request Common references, accesses and ID. Key is set from the fill.
 * @param fill Byte value, range and bounded deterministic delay.
 * @param completionOut Accepted completion on success. Unchanged on failure.
 * @return Validation or common admission status.
 */
oserr_t
GraphicsTestSubmit(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    const struct GraphicsTestFill*   fill,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Submit a typed test copy through the common admission path.
 * @param service Test core on its serialized executor.
 * @param caller Authenticated caller.
 * @param session Active session.
 * @param request Common references, accesses and ID. Key is set from the copy.
 * @param copy Ranges and bounded deterministic delay.
 * @param completionOut Accepted completion on success. Unchanged on failure.
 * @return Validation or common admission status.
 */
oserr_t
GraphicsTestSubmitCopy(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    const struct GraphicsTestCopy*   copy,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Submit an ordering-only test job through the common admission path.
 * @param service Test core on its serialized executor.
 * @param caller Authenticated caller.
 * @param session Active session.
 * @param request Common references, accesses and ID. Key is set from the order.
 * @param order Bounded deterministic delay.
 * @param completionOut Accepted completion on success. Unchanged on failure.
 * @return Validation or common admission status.
 */
oserr_t
GraphicsTestSubmitOrder(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    const struct GraphicsTestOrder*  order,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Advance deterministic test time and common work without sleeping.
 * Each step moves the device one tick and calls GraphicsServiceProgress with
 * the test clock in backend->Now. The clock itself does not move.
 * @param backend Live test device.
 * @param service Associated serialized core, including a closing core.
 * @param ticks Number of progress steps; no client is needed for this call.
 * @return First progress/cleanup error while still attempting every step.
 */
oserr_t
GraphicsTestAdvance(
    _InOut_ struct GraphicsTestBackend* backend,
    _InOut_ struct GraphicsService*     service,
    _In_    uint32_t                    ticks);
#endif
