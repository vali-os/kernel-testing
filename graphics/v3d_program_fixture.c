/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The host fixture of the V3D board test program. See v3d_program_fixture.h.
 */
#include "v3d_program_fixture.h"
#include "shm_host.h"
#include "transport.h"
#include "../../modules/graphics/common/private.h"
#include <aio.h>
#include <os/shm.h>
#include <os/types/syslog.h>
#include <assert.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Worker steps a bring-up may take, and steps one call may wait for its
// reply. A job that hangs needs two hang checks 500 ms apart and a reset.
#define FIXTURE_SETTLE_STEPS 128U
#define FIXTURE_CALL_STEPS   1000U
// Steps the driver may take to finish a release that was busy.
#define FIXTURE_DRAIN_STEPS  1000U

// Room for one formatted line, more than any line of the program or the
// driver, and how every line of the program starts.
#define FIXTURE_LOG_BYTES          1024U
#define FIXTURE_PROGRAM_LINE_START "v3d-"

// Feature bit 9 of describe_gpu (graphics_v3d.gr): session jobs.
#define FIXTURE_FEATURE_SESSION_JOBS (UINT64_C(1) << 9)
// Feature bit 3 of get_device (graphics.gr): client views without access calls.
#define FIXTURE_FEATURE_VIEWS_ANY_TIME (UINT64_C(1) << 3)
// Feature bit 5 of get_device: imported buffers.
#define FIXTURE_FEATURE_IMPORT (UINT64_C(1) << 5)

struct V3dProgramFixture g_v3dProgram;

// The longest message the host's OSSysLogWrite formatted since it was last
// set to zero (testing/fence_test_logging.c).
extern atomic_uint g_fenceLogLongest;

/////////////////////////////////////////////////////////////////////////////
// The releases.

/**
 * Records one release reply, and changes it to a refusal when the test asks
 * for one. Returns the status to send.
 */
static oserr_t
__RecordRelease(
    _In_ enum V3dProgramReleased kind,
    _In_ oserr_t                 status)
{
    if (g_v3dProgram.RefusedRelease == kind) {
        g_v3dProgram.RefusedRelease = V3dProgramReleasedNone;
        status = g_v3dProgram.RefusedStatus;
    }
    assert(g_v3dProgram.ReleaseCount < V3D_PROGRAM_MAX_RELEASES);
    g_v3dProgram.Releases[g_v3dProgram.ReleaseCount++] = (struct V3dProgramRelease) { kind, status };
    return status;
}

/*
 * The replies of the five release operations go through these wrappers,
 * which record each one before it is sent.
 */
#define __RELEASE_WRAPPER(operation, kind)                                       \
    int __real_ctt_graphics_##operation##_response(struct gracht_message*, oserr_t); \
    int __wrap_ctt_graphics_##operation##_response(struct gracht_message*, oserr_t); \
    int __wrap_ctt_graphics_##operation##_response(                              \
        struct gracht_message* message,                                          \
        oserr_t                status)                                           \
    {                                                                            \
        status = __RecordRelease(kind, status);                                  \
        return __real_ctt_graphics_##operation##_response(message, status);      \
    }

__RELEASE_WRAPPER(release_completion, V3dProgramReleasedCompletion)
__RELEASE_WRAPPER(release_mapping, V3dProgramReleasedMapping)
__RELEASE_WRAPPER(release_buffer, V3dProgramReleasedBuffer)
__RELEASE_WRAPPER(release_context, V3dProgramReleasedContext)
__RELEASE_WRAPPER(close, V3dProgramReleasedSession)

/////////////////////////////////////////////////////////////////////////////
// The log.

void
__real_OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...);

/**
 * Counts the lines of the program (ProgramLines), then hands the line to
 * the host's OSSysLogWrite (testing/fence_test_logging.c), which keeps the
 * length of the longest one. The line is formatted here once, so the host
 * function gets it as one argument, with the same length.
 */
void
__wrap_OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    message[FIXTURE_LOG_BYTES];
    va_list arguments;
    int     length;

    va_start(arguments, format);
    length = vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    assert(length >= 0 && (size_t)length < sizeof(message));
    if (strncmp(message, FIXTURE_PROGRAM_LINE_START, strlen(FIXTURE_PROGRAM_LINE_START)) == 0) {
        g_v3dProgram.ProgramLines++;
    }
    __real_OSSysLogWrite(level, "%s", message);
}

/////////////////////////////////////////////////////////////////////////////
// The worker.

/**
 * One worker step of the module as the service's security group, then the
 * GPU stand-in of the test.
 */
static void
__WorkerStep(void)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);

    V3dModuleStep(&g_v3dProgram.Module);
    if (g_v3dProgram.Hooks.AfterStep != NULL) {
        g_v3dProgram.Hooks.AfterStep();
    }
    GraphicsShmHostSwitchGroup(previous);
}

/////////////////////////////////////////////////////////////////////////////
// The driver's answers and the program's requests.

int
__real_ctt_graphics_v3d_describe_gpu_response(
    _In_    struct gracht_message*      message,
    _In_    oserr_t                     status,
    _In_    struct ctt_graphicsv3dinfo* info);

/**
 * describe_gpu as the driver answers it, or with major version 5 and minor
 * 0, or without feature bit 9 (session jobs).
 */
int
__wrap_ctt_graphics_v3d_describe_gpu_response(
    _In_    struct gracht_message*      message,
    _In_    oserr_t                     status,
    _In_    struct ctt_graphicsv3dinfo* info)
{
    struct ctt_graphicsv3dinfo reply = *info;

    if (status == OS_EOK && g_v3dProgram.Identity == V3dProgramIdentityVersion50) {
        reply.Core0Ident0 = (reply.Core0Ident0 & 0x00FFFFFFU) | (5U << 24);
        reply.Core0Ident1 &= ~0xFU;
    }
    if (status == OS_EOK && g_v3dProgram.Features == V3dProgramFeaturesListJobsOnly) {
        reply.Features &= ~FIXTURE_FEATURE_SESSION_JOBS;
    }
    return __real_ctt_graphics_v3d_describe_gpu_response(message, status, &reply);
}

int
__real_ctt_graphics_get_device_response(
    _In_    struct gracht_message*         message,
    _In_    oserr_t                        status,
    _In_    struct ctt_graphicsdeviceinfo* info);

/** get_device as the driver answers it, or with feature bit 3 or 5 clear. */
int
__wrap_ctt_graphics_get_device_response(
    _In_    struct gracht_message*         message,
    _In_    oserr_t                        status,
    _In_    struct ctt_graphicsdeviceinfo* info)
{
    struct ctt_graphicsdeviceinfo reply = *info;

    if (status == OS_EOK && g_v3dProgram.ViewsBit == V3dProgramViewsBitClear) {
        reply.Features &= ~FIXTURE_FEATURE_VIEWS_ANY_TIME;
    }
    if (status == OS_EOK && g_v3dProgram.ImportBit == V3dProgramImportBitClear) {
        reply.Features &= ~FIXTURE_FEATURE_IMPORT;
    }
    return __real_ctt_graphics_get_device_response(message, status, &reply);
}

int
__real_ctt_graphics_get_resource_limits_response(
    _In_    struct gracht_message*             message,
    _In_    oserr_t                            status,
    _In_    struct ctt_graphicsresourcelimits* limits);

/** get_resource_limits as the driver answers it, or with MaxBuffersAnswer buffers. */
int
__wrap_ctt_graphics_get_resource_limits_response(
    _In_    struct gracht_message*             message,
    _In_    oserr_t                            status,
    _In_    struct ctt_graphicsresourcelimits* limits)
{
    struct ctt_graphicsresourcelimits reply = *limits;

    if (status == OS_EOK && g_v3dProgram.MaxBuffersAnswer != 0) {
        reply.MaxBuffers = g_v3dProgram.MaxBuffersAnswer;
    }
    return __real_ctt_graphics_get_resource_limits_response(message, status, &reply);
}

int
__real_ctt_graphics_create_mapping_response(
    _In_    struct gracht_message*                message,
    _In_    oserr_t                               status,
    _In_    struct ctt_graphicsobjectref*         mapping,
    _In_    struct ctt_graphicsmappinginfo*       info);

/** create_mapping as the driver answers it, or with another GPU address for the chosen request. */
int
__wrap_ctt_graphics_create_mapping_response(
    _In_    struct gracht_message*                message,
    _In_    oserr_t                               status,
    _In_    struct ctt_graphicsobjectref*         mapping,
    _In_    struct ctt_graphicsmappinginfo*       info)
{
    struct ctt_graphicsmappinginfo reply = *info;

    g_v3dProgram.MappingReplies++;
    if (status == OS_EOK && g_v3dProgram.MappingReplies == g_v3dProgram.ChangedMapping) {
        reply.Address = g_v3dProgram.ChangedAddress;
    }
    return __real_ctt_graphics_create_mapping_response(message, status, mapping, &reply);
}

int
__real_ctt_graphics_create_buffer(
    _In_    gracht_client_t*                     client,
    _In_    struct gracht_message_context*       context,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const uint64_t                       creationId,
    _In_    const uint64_t                       size);

/** Counts the program's create_buffer requests, and makes the chosen one find no storage. */
int
__wrap_ctt_graphics_create_buffer(
    _In_    gracht_client_t*                     client,
    _In_    struct gracht_message_context*       context,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const uint64_t                       creationId,
    _In_    const uint64_t                       size)
{
    g_v3dProgram.BufferCreates++;
    g_graphicsDmaHost.FailCreateStorage = g_v3dProgram.BufferCreates == g_v3dProgram.FailBufferCreate;
    return __real_ctt_graphics_create_buffer(client, context, session, creationId, size);
}

int
__real_ctt_graphics_create_buffer_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   struct ctt_graphicsobjectref*  buffer);

/** Lets storage be found again once the answer to a failed create_buffer is in. */
int
__wrap_ctt_graphics_create_buffer_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   struct ctt_graphicsobjectref*  buffer)
{
    g_graphicsDmaHost.FailCreateStorage = false;
    return __real_ctt_graphics_create_buffer_result(client, context, status, buffer);
}

int
__real_ctt_graphics_v3d_submit_cl(
    _In_    gracht_client_t*                         client,
    _In_    struct gracht_message_context*           context,
    _In_    const struct ctt_graphicssessionref*     session,
    _In_    const uint32_t                           version,
    _In_    const struct ctt_graphicsobjectref*      jobContext,
    _In_    const uint64_t                           requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands);

/**
 * Copies what the program asked the driver for, and when, and then moves the
 * clock by SubmitClockStepNs before the request goes out. __Await records
 * what the model shows when the answer arrives.
 */
int
__wrap_ctt_graphics_v3d_submit_cl(
    _In_    gracht_client_t*                         client,
    _In_    struct gracht_message_context*           context,
    _In_    const struct ctt_graphicssessionref*     session,
    _In_    const uint32_t                           version,
    _In_    const struct ctt_graphicsobjectref*      jobContext,
    _In_    const uint64_t                           requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands)
{
    assert(commands->Accesses_count <= V3D_PROGRAM_MAX_ACCESSES);
    assert(g_v3dProgram.Submits < V3D_PROGRAM_MAX_JOBS);
    if (g_v3dProgram.Window == V3dProgramWindowNotOpened) {
        g_v3dProgram.Window = V3dProgramWindowOpen;
        g_v3dProgram.LinesAtWindowOpen = g_v3dProgram.ProgramLines;
    }
    g_v3dProgram.SentAt[g_v3dProgram.Submits++] = g_v3dProgram.Module.Now;
    g_v3dProgram.Commands = *commands;
    memcpy(g_v3dProgram.Accesses, commands->Accesses, commands->Accesses_count * sizeof(commands->Accesses[0]));
    g_v3dProgram.Commands.Accesses = g_v3dProgram.Accesses;
    g_v3dProgram.Commands.BinningDependencies = NULL;
    g_v3dProgram.Commands.RenderingDependencies = NULL;
    g_v3dProgram.SubmitMessage = context;
    g_v3dProgram.Module.Now += g_v3dProgram.SubmitClockStepNs;
    return __real_ctt_graphics_v3d_submit_cl(client, context, session, version, jobContext, requestId, commands);
}

int
__real_ctt_graphics_wait_completion(
    _In_    gracht_client_t*                     client,
    _In_    struct gracht_message_context*       context,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  completion,
    _In_    const uint64_t                       deadline);

/**
 * Notes the first wait of the quiet window whose deadline has passed
 * already, the busy step of the write-while-busy test. The window closes
 * when its answer is read.
 */
int
__wrap_ctt_graphics_wait_completion(
    _In_    gracht_client_t*                     client,
    _In_    struct gracht_message_context*       context,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  completion,
    _In_    const uint64_t                       deadline)
{
    if (g_v3dProgram.Window == V3dProgramWindowOpen && deadline <= g_v3dProgram.Module.Now) {
        g_v3dProgram.Window = V3dProgramWindowWaitSent;
    }
    return __real_ctt_graphics_wait_completion(client, context, session, completion, deadline);
}

int
__real_ctt_graphics_wait_completion_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   oserr_t*                       result);

/**
 * Records when the program read the answer that a job ended. The program
 * reads its clock right after this, and the clock moves only in worker
 * steps, so the time the program measures is EndedAt less SentAt.
 */
int
__wrap_ctt_graphics_wait_completion_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   oserr_t*                       result)
{
    int read = __real_ctt_graphics_wait_completion_result(client, context, status, result);

    // The program logs its answer to the busy step only after this read.
    if (g_v3dProgram.Window == V3dProgramWindowWaitSent) {
        g_v3dProgram.Window = V3dProgramWindowClosed;
        g_v3dProgram.LinesInWindow = g_v3dProgram.ProgramLines - g_v3dProgram.LinesAtWindowOpen;
    }

    if (read == 0 && *status == OS_EOK) {
        assert(g_v3dProgram.Ended < V3D_PROGRAM_MAX_JOBS);
        g_v3dProgram.EndedAt[g_v3dProgram.Ended++] = g_v3dProgram.Module.Now;
    }
    return read;
}

int
__real_ctt_graphics_export_buffer_view(
    _In_    gracht_client_t*                     client,
    _In_    struct gracht_message_context*       context,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  buffer,
    _In_    const enum ctt_graphicsviewaccess    access);

/** Records the buffer and the access of every client view the program asks for. */
int
__wrap_ctt_graphics_export_buffer_view(
    _In_    gracht_client_t*                     client,
    _In_    struct gracht_message_context*       context,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  buffer,
    _In_    const enum ctt_graphicsviewaccess    access)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;
    uint32_t               i;

    for (i = 0; i < g_v3dProgram.StepsBeforeExport; i++) {
        __WorkerStep();
    }
    assert(g_v3dProgram.ViewCount < V3D_PROGRAM_MAX_VIEWS);
    g_v3dProgram.Views[g_v3dProgram.ViewCount++] = (struct V3dProgramView) {
        *buffer, access, model->Render.Starts, model->Render.State
    };
    return __real_ctt_graphics_export_buffer_view(client, context, session, buffer, access);
}

/////////////////////////////////////////////////////////////////////////////
// The device uses.

/**
 * Records one device use of a program buffer. A begin is matched to its
 * buffer by the device page of the mapping's first segment, which the test
 * names (Hooks.BufferAt). A reset clears the GPU's page table base, so an
 * end is matched to its begin by the mapping instead.
 */
static void
__RecordUse(
    _In_ enum V3dProgramUseEvent  event,
    _In_ const struct DMAMapping* mapping)
{
    const struct V3dModel*   model = &g_v3dProgram.Module.Model;
    const struct DMASegment* segments;
    uint32_t                 count;
    uint32_t                 buffer = 0;
    bool                     known = false;
    uint32_t                 i;

    if (event == V3dProgramUseBegan && g_v3dProgram.Hooks.BufferAt != NULL) {
        segments = DMAMappingSegments(mapping, &count);
        assert(segments != NULL && count > 0);
        known = g_v3dProgram.Hooks.BufferAt(segments[0].Address, &buffer);
    }
    for (i = g_v3dProgram.UseCount; event == V3dProgramUseEnded && i > 0; i--) {
        if (g_v3dProgram.Uses[i - 1].Mapping == mapping) {
            buffer = g_v3dProgram.Uses[i - 1].Buffer;
            known = true;
            break;
        }
    }
    if (!known) {
        return;
    }
    assert(g_v3dProgram.UseCount < V3D_PROGRAM_MAX_USES);
    g_v3dProgram.Uses[g_v3dProgram.UseCount++] = (struct V3dProgramUse) {
        event, buffer, mapping, model->Binning.Starts, model->Render.Starts, model->Render.State
    };
}

oserr_t
__real_DMABeginUse(
    _In_    struct DMAMapping*   mapping,
    _InOut_ struct DMAUse*       use,
    _In_    enum SHMWaitMode     mode,
    _In_    const OSTimestamp_t* deadline);

/** Records each device use the hardware library begins. */
oserr_t
__wrap_DMABeginUse(
    _In_    struct DMAMapping*   mapping,
    _InOut_ struct DMAUse*       use,
    _In_    enum SHMWaitMode     mode,
    _In_    const OSTimestamp_t* deadline)
{
    oserr_t status = __real_DMABeginUse(mapping, use, mode, deadline);

    if (status == OS_EOK) {
        __RecordUse(V3dProgramUseBegan, mapping);
    }
    return status;
}

oserr_t
__real_DMAEndUse(
    _InOut_ struct DMAUse* use);

/** Records each device use the hardware library ends. */
oserr_t
__wrap_DMAEndUse(
    _InOut_ struct DMAUse* use)
{
    struct DMAMapping* mapping = use->Mapping;
    oserr_t            status = __real_DMAEndUse(use);

    if (status == OS_EOK) {
        __RecordUse(V3dProgramUseEnded, mapping);
    }
    return status;
}

/////////////////////////////////////////////////////////////////////////////
// The CPU access calls of the program.

oserr_t __real_SHMAccessOpen(const OSHandle_t*, size_t, size_t, struct SHMAccessSession*);
oserr_t __real_SHMAccessBeginCpu(struct SHMAccessSession*, enum SHMCpuAccess, enum SHMWaitMode,
                                 const OSTimestamp_t*);
oserr_t __real_SHMAccessEndCpu(struct SHMAccessSession*);
oserr_t __real_SHMAccessClose(struct SHMAccessSession*);

/**
 * Whether a call comes from the program. The program runs as its own
 * security group (V3dProgramRun), and the service as the service group.
 */
static bool
__CalledByProgram(void)
{
    return g_graphicsShmHost.CurrentGroup != GRAPHICS_SHM_HOST_SERVICE_GROUP;
}

oserr_t
__wrap_SHMAccessOpen(
    _In_    const OSHandle_t*        buffer,
    _In_    size_t                   offset,
    _In_    size_t                   length,
    _InOut_ struct SHMAccessSession* session)
{
    if (__CalledByProgram()) {
        g_v3dProgram.AccessCalls.Opens++;
    }
    return __real_SHMAccessOpen(buffer, offset, length, session);
}

oserr_t
__wrap_SHMAccessBeginCpu(
    _In_ struct SHMAccessSession* session,
    _In_ enum SHMCpuAccess        access,
    _In_ enum SHMWaitMode         mode,
    _In_ const OSTimestamp_t*     deadline)
{
    if (__CalledByProgram()) {
        g_v3dProgram.AccessCalls.Begins++;
    }
    return __real_SHMAccessBeginCpu(session, access, mode, deadline);
}

oserr_t
__wrap_SHMAccessEndCpu(
    _In_ struct SHMAccessSession* session)
{
    if (__CalledByProgram()) {
        g_v3dProgram.AccessCalls.Ends++;
    }
    return __real_SHMAccessEndCpu(session);
}

oserr_t
__wrap_SHMAccessClose(
    _InOut_ struct SHMAccessSession* session)
{
    if (__CalledByProgram()) {
        g_v3dProgram.AccessCalls.Closes++;
    }
    return __real_SHMAccessClose(session);
}

/////////////////////////////////////////////////////////////////////////////
// The transport the program is given.

/** Handles every request that has arrived, as the service would. */
static void
__PumpServer(void)
{
    gracht_aio_event_t events[8];
    int                count;
    int                i;

    count = epoll_wait(gracht_server_get_aio_handle(g_v3dProgram.Module.Server), events, 8, 0);
    assert(count >= 0 || errno == EINTR);
    for (i = 0; i < count; i++) {
        assert(gracht_server_handle_event(g_v3dProgram.Module.Server, events[i].data.fd, events[i].events) == 0);
    }
}

static void
__Prepare(
    _In_  void*                 context,
    _Out_ union V3dTestMessage* message)
{
    // The host link needs nothing behind the message context.
    (void)context;
    (void)message;
}

/**
 * Records what the register model shows when the answer to the last
 * submit_cl arrived, after the given number of worker steps.
 */
static void
__RecordSubmitAnswer(
    _In_ uint32_t steps)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;

    assert(g_v3dProgram.Submits > 0);
    g_v3dProgram.Answers[g_v3dProgram.Submits - 1U] = (struct V3dProgramSubmitAnswer) {
        steps, model->Binning.Starts, model->Render.Starts
    };
    g_v3dProgram.SubmitMessage = NULL;
}

/**
 * Lets the service handle the request and send its reply. A reply that does
 * not come at once is a wait: worker steps run, with the clock and the GPU
 * stand-in, until it comes. The service runs as its own security group, and
 * the program as the test process's.
 */
static oserr_t
__Await(
    _In_ void*                          context,
    _In_ struct gracht_message_context* message)
{
    uuid_t   previous;
    uint32_t step;
    (void)context;

    for (step = 0; step < FIXTURE_CALL_STEPS; step++) {
        previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);
        __PumpServer();
        GraphicsShmHostSwitchGroup(previous);
        while (gracht_client_wait_message(g_v3dProgram.Client, NULL, 0) == 0) {
        }
        if (gracht_client_get_status(g_v3dProgram.Client, message) != GRACHT_MESSAGE_INPROGRESS) {
            if (message == g_v3dProgram.SubmitMessage) {
                __RecordSubmitAnswer(step);
            }
            return OS_EOK;
        }

        __WorkerStep();
    }
    fprintf(stderr, "v3d program fixture: a call waited for more than %u worker steps\n", step);
    abort();
}

static uint64_t
__Now(
    _In_ void* context)
{
    (void)context;
    return g_v3dProgram.Module.Now;
}

/////////////////////////////////////////////////////////////////////////////
// Setup, run and checks.

static void
__TakeCounts(
    _Out_ struct V3dProgramCounts* counts)
{
    counts->ShmBuffers = g_graphicsShmHost.LiveBuffers;
    counts->ShmStorage = g_graphicsShmHost.LiveStorage;
    counts->ShmExports = g_graphicsShmHost.LiveExports;
    counts->ShmTokenAttachments = g_graphicsShmHost.LiveTokenAttachments;
    counts->ShmSessions = g_graphicsShmHost.LiveSessions;
    counts->DmaBuffers = g_graphicsDmaHost.LiveBuffers;
    counts->DmaMappings = g_graphicsDmaHost.LiveMappings;
    counts->DmaUses = g_graphicsDmaHost.ActiveUses;
}

void
V3dProgramStart(
    _In_ enum V3dModelGpu              gpu,
    _In_ const struct V3dProgramHooks* hooks)
{
    struct V3dModuleFixture* module = &g_v3dProgram.Module;

    memset(&g_v3dProgram, 0, sizeof(g_v3dProgram));
    V3dModulePrepare(module, gpu);
    assert(V3dModuleRegister(module) == OS_EOK);
    V3dModuleStepsUntilSettled(module, FIXTURE_SETTLE_STEPS);
    assert(module->Device.Stage == V3dDeviceServing);

    g_v3dProgram.Client = GraphicsHostConnect(module->Name);
    assert(gracht_server_handle_event(module->Server, module->Listener, 0) == 0);
    g_v3dProgram.Transport = (struct V3dTestTransport) {
        .Client = g_v3dProgram.Client,
        .Context = NULL,
        .Prepare = __Prepare,
        .Await = __Await,
        .Now = __Now
    };
    g_v3dProgram.Hooks = *hooks;
    g_v3dProgram.Identity = V3dProgramIdentityOfTheModel;
    g_v3dProgram.Features = V3dProgramFeaturesOfTheDriver;
    g_v3dProgram.ViewsBit = V3dProgramViewsBitOfTheDriver;
    g_v3dProgram.ImportBit = V3dProgramImportBitOfTheDriver;
    g_v3dProgram.RefusedRelease = V3dProgramReleasedNone;
    g_v3dProgram.RefusedStatus = OS_EUNKNOWN;
    __TakeCounts(&g_v3dProgram.Before);
}

void
V3dProgramRun(
    _In_ void (*test)(const struct V3dTestTransport* transport))
{
    uuid_t previous = GraphicsShmHostSwitchGroup((uuid_t)getpid());

    atomic_store(&g_fenceLogLongest, 0);
    test(&g_v3dProgram.Transport);
    GraphicsShmHostSwitchGroup(previous);
    g_v3dProgram.LongestLine = atomic_load(&g_fenceLogLongest);
    if (g_v3dProgram.LongestLine > OSKERNELLOG_MESSAGE_MAX) {
        fprintf(stderr, "a line of %u bytes was logged, the system log keeps %u\n", g_v3dProgram.LongestLine,
                OSKERNELLOG_MESSAGE_MAX);
        assert(0 && "a log line is longer than Vali's system log takes");
    }
}

void
V3dProgramFinish(void)
{
    gracht_client_shutdown(g_v3dProgram.Client);
    g_v3dProgram.Client = NULL;
    V3dModuleFinish(&g_v3dProgram.Module);
}

void
V3dProgramExpectReleases(
    _In_ const struct V3dProgramRelease* expected,
    _In_ uint32_t                        count)
{
    uint32_t i;

    if (g_v3dProgram.ReleaseCount != count) {
        fprintf(stderr, "%u releases, expected %u\n", g_v3dProgram.ReleaseCount, count);
        assert(0 && "the program made other releases");
    }
    for (i = 0; i < count; i++) {
        const struct V3dProgramRelease* release = &g_v3dProgram.Releases[i];

        if (release->Kind != expected[i].Kind || release->Status != expected[i].Status) {
            fprintf(stderr, "release %u: kind %u answered %u, expected kind %u answered %u\n", i, release->Kind,
                release->Status, expected[i].Kind, expected[i].Status);
            assert(0 && "the program released in another order");
        }
    }
}

static bool
__AllSessionsFree(void)
{
    const struct GraphicsService* service = g_v3dProgram.Module.Device.Graphics;
    uint32_t                      i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        if (service->Sessions[i].State != GraphicsSlotFree) {
            return false;
        }
    }
    return true;
}

void
V3dProgramExpectNothingLeft(
    _In_ const struct V3dTestRun* run)
{
    struct V3dProgramCounts after;
    uint32_t                i;

    assert(run->HeldCount == 0);
    assert(run->ReleaseFailures == (run->Result.Step == V3dTestStepRelease ? 1U : 0U));
    for (i = 0; i < FIXTURE_DRAIN_STEPS && !__AllSessionsFree(); i++) {
        V3dModuleStep(&g_v3dProgram.Module);
    }
    assert(__AllSessionsFree());
    __TakeCounts(&after);
    assert(memcmp(&after, &g_v3dProgram.Before, sizeof(after)) == 0);
}

void
V3dProgramExpectSummary(
    _In_ const struct V3dTestResult* result,
    _In_ const char*                 expected)
{
    char summary[V3D_TEST_REASON_BYTES + 64U];

    V3dTestSummary(result, summary, sizeof(summary));
    if (strcmp(summary, expected) != 0) {
        fprintf(stderr, "summary \"%s\"\nexpected \"%s\"\n", summary, expected);
        assert(0 && "the summary line differs");
    }
}

void
V3dProgramExpectFailure(
    _In_ const struct V3dTestResult* result,
    _In_ enum V3dTestStep            step,
    _In_ oserr_t                     status)
{
    if (result->Verdict != V3dTestFailed || result->Step != step) {
        fprintf(stderr, "verdict %u at %s (%s), expected a failure at %s\n", result->Verdict,
            V3dTestStepName(result->Step), result->Reason, V3dTestStepName(step));
        assert(0 && "the run failed at another step");
    }
    assert(result->Status == status);
}

bool
V3dProgramSameObject(
    _In_ const struct ctt_graphicsobjectref* left,
    _In_ const struct ctt_graphicsobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation && left->Type == right->Type;
}

void
V3dProgramHangNextJob(void)
{
    struct V3dModelScript hang = {
        .BinningTicks = 1,
        .RenderTicks = 2,
        .BinningEnd = V3dModelEndsNormally,
        .RenderEnd = V3dModelHangs
    };

    V3dModelAddScript(&g_v3dProgram.Module.Model, &hang);
}
