/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"
#include <stdlib.h>
#include <string.h>

// Longest deterministic delay a test job may ask for, in device ticks.
#define GRAPHICS_TEST_MAX_DELAY 1024U

enum __TestJobKind {
    __TestJobFill,
    __TestJobCopy,
    __TestJobOrder
};

/**
 * Where a test job is in its work. A copy starts at Read, a fill at Write. Each
 * CPU interval has its own End step, so a failed End is retried alone and the
 * bytes are never read or written twice.
 */
enum __TestJobStep {
    __TestStepRead,
    __TestStepEndRead,
    __TestStepWrite,
    __TestStepEndWrite,
    __TestStepDone
};

/**
 * Snapshot of one typed command and the storage it uses, never a pointer into
 * IPC. Source is used only by a copy. Bounce holds the copied bytes between the
 * read and the write.
 */
struct __TestJob {
    enum __TestJobKind  Kind;
    enum __TestJobStep  Step;
    void*               Source;
    void*               Destination;
    uint64_t            SourceOffset;
    uint64_t            DestinationOffset;
    uint64_t            Length;
    uint32_t            Value;
    uint32_t            DelayTicks;
    uint64_t            ReadyTick;
    oserr_t             Result;
    uint8_t             Bounce[GRAPHICS_TEST_MAX_COPY];
};

/** A write access whose range fits, and covers the buffer for Overwrite. */
static bool
__ValidWrite(
    _In_    const struct GraphicsResolvedAccess* access,
    _In_    uint64_t                             offset,
    _In_    uint64_t                             length)
{
    if (access->Mode != GraphicsAccessWrite && access->Mode != GraphicsAccessOverwrite) {
        return false;
    }
    if (!GraphicsBufferRangeValid(access->Size, offset, length)) {
        return false;
    }
    return access->Mode != GraphicsAccessOverwrite || (offset == 0 && length == access->Size);
}

static oserr_t
__CheckFill(
    _In_    const struct GraphicsJobResources* resources,
    _In_    const struct GraphicsTestFill*     fill)
{
    if (resources->AccessCount != 1) {
        return OS_EINVALPARAMS;
    }
    if (!__ValidWrite(&resources->Accesses[0], fill->Offset, fill->Length)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__CheckCopy(
    _In_    const struct GraphicsJobResources* resources,
    _In_    const struct GraphicsTestCopy*     copy)
{
    const struct GraphicsResolvedAccess* source = &resources->Accesses[0];

    if (resources->AccessCount < 2 || copy->Length > GRAPHICS_TEST_MAX_COPY) {
        return OS_EINVALPARAMS;
    }
    if (source->Mode != GraphicsAccessRead ||
        !GraphicsBufferRangeValid(source->Size, copy->SourceOffset, copy->Length)) {
        return OS_EINVALPARAMS;
    }
    if (!__ValidWrite(&resources->Accesses[1], copy->DestinationOffset, copy->Length)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

/**
 * @brief Allocate a job record after the command was checked.
 * @return OS_EOK, or OS_EOOM when FailPrepare is set or memory runs out.
 */
static oserr_t
__CreateJob(
    _InOut_ struct GraphicsTestBackend* backend,
    _Out_   struct __TestJob**          jobOut)
{
    struct __TestJob* job;

    if (backend->Execution.FailPrepare) {
        return OS_EOOM;
    }
    job = calloc(1, sizeof(*job));
    if (job == NULL) {
        return OS_EOOM;
    }
    // A preset failure result skips all storage access, like a job that the
    // device rejected after Start.
    job->Result = backend->Execution.Result;
    backend->Execution.LiveJobs++;
    *jobOut = job;
    return OS_EOK;
}

/** Keep the accesses this Prepare call received, for tests to inspect. */
static void
__RecordAccesses(
    _InOut_ struct GraphicsTestBackend*        backend,
    _In_    const struct GraphicsJobResources* resources)
{
    uint32_t i;

    backend->Execution.PrepareCalls++;
    backend->Execution.PreparedCount = resources->AccessCount;
    for (i = 0; i < resources->AccessCount && i < GRAPHICS_TEST_RECORDED_ACCESSES; i++) {
        backend->Execution.Prepared[i] = resources->Accesses[i];
    }
}

static oserr_t
__PrepareFill(
    _In_    void*                              device,
    _In_    const struct GraphicsJobResources* resources,
    _In_    const void*                        command,
    _Out_   void**                             preparedOut)
{
    struct GraphicsTestBackend*    backend = device;
    const struct GraphicsTestFill* fill = command;
    struct __TestJob*              job;
    oserr_t                        status;

    __RecordAccesses(backend, resources);
    status = __CheckFill(resources, fill);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateJob(backend, &job);
    if (status != OS_EOK) {
        return status;
    }
    job->Kind = __TestJobFill;
    job->Step = job->Result == OS_EOK ? __TestStepWrite : __TestStepDone;
    job->Destination = resources->Accesses[0].Storage;
    job->DestinationOffset = fill->Offset;
    job->Length = fill->Length;
    job->Value = fill->Value;
    job->DelayTicks = fill->DelayTicks;
    *preparedOut = job;
    return OS_EOK;
}

static oserr_t
__PrepareCopy(
    _In_    void*                              device,
    _In_    const struct GraphicsJobResources* resources,
    _In_    const void*                        command,
    _Out_   void**                             preparedOut)
{
    struct GraphicsTestBackend*    backend = device;
    const struct GraphicsTestCopy* copy = command;
    struct __TestJob*              job;
    oserr_t                        status;

    __RecordAccesses(backend, resources);
    status = __CheckCopy(resources, copy);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateJob(backend, &job);
    if (status != OS_EOK) {
        return status;
    }
    job->Kind = __TestJobCopy;
    job->Step = job->Result == OS_EOK ? __TestStepRead : __TestStepDone;
    job->Source = resources->Accesses[0].Storage;
    job->Destination = resources->Accesses[1].Storage;
    job->SourceOffset = copy->SourceOffset;
    job->DestinationOffset = copy->DestinationOffset;
    job->Length = copy->Length;
    job->DelayTicks = copy->DelayTicks;
    *preparedOut = job;
    return OS_EOK;
}

static oserr_t
__PrepareOrder(
    _In_    void*                              device,
    _In_    const struct GraphicsJobResources* resources,
    _In_    const void*                        command,
    _Out_   void**                             preparedOut)
{
    struct GraphicsTestBackend*     backend = device;
    const struct GraphicsTestOrder* order = command;
    struct __TestJob*               job;
    oserr_t                         status;

    __RecordAccesses(backend, resources);
    status = __CreateJob(backend, &job);
    if (status != OS_EOK) {
        return status;
    }
    // The job touches no bytes, so it has no work steps.
    job->Kind = __TestJobOrder;
    job->Step = __TestStepDone;
    job->DelayTicks = order->DelayTicks;
    *preparedOut = job;
    return OS_EOK;
}

static oserr_t
__StartJob(
    _In_    void* device,
    _InOut_ void* preparedJob)
{
    struct GraphicsTestBackend* backend = device;
    struct __TestJob*           job = preparedJob;

    backend->Execution.StartCalls++;
    if (backend->Execution.FailStart) {
        return OS_EDEVFAULT;
    }
    // No host thread races the core. Delayed work becomes eligible only after
    // explicit device ticks; polling the public completion never runs the job.
    job->ReadyTick = backend->Execution.Tick + job->DelayTicks;
    return OS_EOK;
}

/**
 * @brief Begin one CPU interval through the storage callbacks.
 * @return OS_EOK with the address, OS_EINPROGRESS when the storage is busy and
 *         the step should be tried again later, or OS_EOK with the step moved
 *         to Done and the error recorded as the job result. No access started
 *         in the last two cases.
 */
static oserr_t
__BeginStep(
    _InOut_ struct GraphicsTestBackend* backend,
    _InOut_ struct __TestJob*           job,
    _InOut_ void*                       storage,
    _In_    uint64_t                    offset,
    _In_    enum GraphicsCpuMode        mode,
    _Out_   void**                      addressOut)
{
    oserr_t status;

    status = backend->Storage->BeginCpu(backend, storage, offset, (size_t)job->Length, mode, addressOut);
    if (status == OS_EBUSY) {
        return OS_EINPROGRESS;
    }
    if (status != OS_EOK) {
        job->Result = status;
        job->Step = __TestStepDone;
    }
    return OS_EOK;
}

/**
 * @brief Run one step of a job's work.
 * @return OS_EOK when the step finished, OS_EINPROGRESS to try again later, or
 *         an End error. A failed End keeps the step, so only End is repeated.
 */
static oserr_t
__RunStep(
    _InOut_ struct GraphicsTestBackend* backend,
    _InOut_ struct __TestJob*           job)
{
    void*   address = NULL;
    oserr_t status;

    switch (job->Step) {
        case __TestStepRead:
            status = __BeginStep(backend, job, job->Source, job->SourceOffset, GraphicsCpuRead, &address);
            if (status != OS_EOK || job->Step == __TestStepDone) {
                return status;
            }
            memcpy(job->Bounce, address, (size_t)job->Length);
            job->Step = __TestStepEndRead;
            return OS_EOK;
        case __TestStepEndRead:
            status = backend->Storage->EndCpu(backend, job->Source);
            if (status != OS_EOK) {
                return status;
            }
            job->Step = __TestStepWrite;
            return OS_EOK;
        case __TestStepWrite:
            status = __BeginStep(
                backend, job, job->Destination, job->DestinationOffset, GraphicsCpuWrite, &address
            );
            if (status != OS_EOK || job->Step == __TestStepDone) {
                return status;
            }
            if (job->Kind == __TestJobFill) {
                memset(address, (int)job->Value, (size_t)job->Length);
            } else {
                memcpy(address, job->Bounce, (size_t)job->Length);
            }
            job->Step = __TestStepEndWrite;
            return OS_EOK;
        case __TestStepEndWrite:
            status = backend->Storage->EndCpu(backend, job->Destination);
            if (status != OS_EOK) {
                return status;
            }
            job->Step = __TestStepDone;
            return OS_EOK;
        default:
            return OS_EOK;
    }
}

static oserr_t
__PollJob(
    _In_    void*    device,
    _InOut_ void*    preparedJob,
    _Out_   oserr_t* resultOut)
{
    struct GraphicsTestBackend* backend = device;
    struct __TestJob*           job = preparedJob;
    oserr_t                     status;

    if (backend->Execution.PollError) {
        return OS_EUNKNOWN;
    }
    if (backend->Execution.Hang || backend->Execution.Tick < job->ReadyTick) {
        return OS_EINPROGRESS;
    }
    while (job->Step != __TestStepDone) {
        status = __RunStep(backend, job);
        if (status != OS_EOK) {
            return status;
        }
    }
    backend->Execution.CompletedJobs++;
    *resultOut = job->Result;
    return OS_EOK;
}

static void
__DestroyJob(
    _In_    void* device,
    _InOut_ void* preparedJob)
{
    struct GraphicsTestBackend* backend = device;

    free(preparedJob);
    backend->Execution.LiveJobs--;
}

const struct GraphicsJobOps g_graphicsTestJobs = {
    .Start = __StartJob,
    .Poll = __PollJob,
    .Destroy = __DestroyJob
};

/** Write a value into the key in little-endian byte order. */
static void
__PutKey(
    _InOut_ uint8_t* key,
    _In_    uint32_t position,
    _In_    uint64_t value,
    _In_    uint32_t bytes)
{
    uint32_t i;

    for (i = 0; i < bytes; i++) {
        key[position + i] = (uint8_t)(value >> (i * 8));
    }
}

oserr_t
GraphicsTestSubmit(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    const struct GraphicsTestFill*   fill,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct GraphicsJobRequest native = *request;

    if (fill->Value > UINT8_MAX || fill->DelayTicks > GRAPHICS_TEST_MAX_DELAY) {
        return OS_EINVALPARAMS;
    }
    // Encode only defined fields in a canonical byte order. Comparing a raw C
    // command struct would make padding bytes part of duplicate-request checks.
    memset(native.Key, 0, sizeof(native.Key));
    native.Key[0] = 1;
    native.Key[1] = (uint8_t)fill->Value;
    __PutKey(native.Key, 2, fill->DelayTicks, 4);
    __PutKey(native.Key, 6, fill->Offset, 8);
    __PutKey(native.Key, 14, fill->Length, 8);
    return GraphicsJobSubmit(service, caller, session, &native, __PrepareFill, fill, completionOut);
}

oserr_t
GraphicsTestSubmitCopy(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    const struct GraphicsTestCopy*   copy,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct GraphicsJobRequest native = *request;

    if (copy->DelayTicks > GRAPHICS_TEST_MAX_DELAY) {
        return OS_EINVALPARAMS;
    }
    memset(native.Key, 0, sizeof(native.Key));
    native.Key[0] = 2;
    __PutKey(native.Key, 1, copy->DelayTicks, 4);
    __PutKey(native.Key, 5, copy->SourceOffset, 8);
    __PutKey(native.Key, 13, copy->DestinationOffset, 8);
    __PutKey(native.Key, 21, copy->Length, 8);
    return GraphicsJobSubmit(service, caller, session, &native, __PrepareCopy, copy, completionOut);
}

oserr_t
GraphicsTestSubmitOrder(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    const struct GraphicsTestOrder*  order,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct GraphicsJobRequest native = *request;

    if (order->DelayTicks > GRAPHICS_TEST_MAX_DELAY) {
        return OS_EINVALPARAMS;
    }
    memset(native.Key, 0, sizeof(native.Key));
    native.Key[0] = 3;
    __PutKey(native.Key, 1, order->DelayTicks, 4);
    return GraphicsJobSubmit(service, caller, session, &native, __PrepareOrder, order, completionOut);
}

oserr_t
GraphicsTestAdvance(
    _InOut_ struct GraphicsTestBackend* backend,
    _InOut_ struct GraphicsService*     service,
    _In_    uint32_t                    ticks)
{
    oserr_t firstError = OS_EOK;
    oserr_t status;
    uint32_t i;

    for (i = 0; i < ticks; i++) {
        backend->Execution.Tick++;
        status = GraphicsServiceProgress(service, backend->Now);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}
