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
 * V3D board test: one function for each call to the driver. See
 * test_calls.h for the shape every call has.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <os/barrier.h>
#include <string.h>

#include "test_calls.h"

/**
 * @brief Store barrier on the program's core, right before a job is sent.
 *
 * The driver's buffers can be uncached for the CPU, and a store to uncached
 * memory can wait in the write buffer of the core that made it. dma_wmb (on
 * AArch64 "dmb oshst") makes every store the program made before it visible
 * before any store after it, and the request that sends the job is one of
 * those. So the GPU cannot start on bytes that are still on their way.
 *
 * Linux 6.8 has no such barrier in Mesa or in the V3D kernel driver's
 * v3d_bin_job_run and v3d_render_job_run. Its only barrier is inside writel
 * (on arm64 dma_wmb before the store), on the core that starts the GPU. On
 * Vali the kernel makes dma_mb on the driver's core when a job's device uses
 * begin and end. That barrier says nothing formal about stores that another
 * core made, so the program makes its own.
 */
static void
__BarrierBeforeJob(void)
{
    dma_wmb();
}

/**
 * @brief Read barrier on the program's core, after the driver answered that
 * a job ended and before the program reads what the job wrote.
 *
 * dma_rmb (on AArch64 "dmb oshld") completes the load of that answer before
 * any later load, so no byte of a buffer is read early, before the job
 * ended. Linux makes dma_rmb after the load in readl, on the driver's core.
 */
static void
__BarrierAfterJob(void)
{
    dma_rmb();
}

static void
__Prepare(
    _In_  struct V3dTestRun*    run,
    _Out_ union V3dTestMessage* message)
{
    memset(message, 0, sizeof(*message));
    run->Transport->Prepare(run->Transport->Context, message);
}

static gracht_client_t*
__Client(
    _In_ struct V3dTestRun* run)
{
    return run->Transport->Client;
}

/**
 * @brief Drops the client's record of a call that failed after it was sent,
 * so a late reply is not kept for it. A record that is gone already is fine.
 */
static void
__Abandon(
    _In_ struct V3dTestRun*             run,
    _In_ const char*                    call,
    _In_ struct gracht_message_context* message)
{
    if (gracht_client_abandon(__Client(run), message) != 0 && errno != ENOENT) {
        WARNING("%s: %s: dropping the failed call failed: errno %i", run->Result.Prefix, call, errno);
    }
}

static oserr_t
__SendFailed(
    _In_ struct V3dTestRun* run,
    _In_ const char*        call)
{
    ERROR("%s: %s: the request could not be sent: errno %i", run->Result.Prefix, call, errno);
    return OS_EPROTOCOL;
}

static oserr_t
__ReadFailed(
    _In_ struct V3dTestRun*             run,
    _In_ const char*                    call,
    _In_ struct gracht_message_context* message)
{
    ERROR("%s: %s: the reply could not be read: errno %i", run->Result.Prefix, call, errno);
    __Abandon(run, call, message);
    return OS_EPROTOCOL;
}

/**
 * @brief Waits for the reply of a call that was sent.
 * @return OS_EOK when the reply is in, the transport's error, or OS_EPROTOCOL
 *         when the message did not complete.
 */
static oserr_t
__AwaitReply(
    _In_ struct V3dTestRun*             run,
    _In_ const char*                    call,
    _In_ struct gracht_message_context* message)
{
    oserr_t status;
    int     state;

    status = run->Transport->Await(run->Transport->Context, message);
    if (status != OS_EOK) {
        ERROR("%s: %s: waiting for the reply failed: %u", run->Result.Prefix, call, status);
        __Abandon(run, call, message);
        return status;
    }

    state = gracht_client_get_status(__Client(run), message);
    if (state != GRACHT_MESSAGE_COMPLETED) {
        ERROR("%s: %s: no reply arrived, message status %i", run->Result.Prefix, call, state);
        __Abandon(run, call, message);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

oserr_t
V3dCallGetDevice(
    _In_  struct V3dTestRun*             run,
    _Out_ struct ctt_graphicsdeviceinfo* infoOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_get_device(__Client(run), &message.Base, 0) != 0) {
        return __SendFailed(run, "get_device");
    }
    status = __AwaitReply(run, "get_device", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_get_device_result(__Client(run), &message.Base, &answer, infoOut) != 0) {
        return __ReadFailed(run, "get_device", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallOpen(
    _InOut_ struct V3dTestRun*      run,
    _In_    uint64_t                features,
    _Out_   struct sys_grant_token* tokenOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_open(__Client(run), &message.Base, run->Device.DeviceId, V3D_TEST_COMMON_VERSION,
            features) != 0) {
        return __SendFailed(run, "open");
    }
    status = __AwaitReply(run, "open", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_open_result(__Client(run), &message.Base, &answer, &run->Session, tokenOut) != 0) {
        return __ReadFailed(run, "open", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallClose(
    _In_ struct V3dTestRun* run)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_close(__Client(run), &message.Base, &run->Session) != 0) {
        return __SendFailed(run, "close");
    }
    status = __AwaitReply(run, "close", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_close_result(__Client(run), &message.Base, &answer) != 0) {
        return __ReadFailed(run, "close", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallDescribeGpu(
    _InOut_ struct V3dTestRun* run)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_v3d_describe_gpu(__Client(run), &message.Base, &run->Session,
            V3D_TEST_EXTENSION_VERSION) != 0) {
        return __SendFailed(run, "describe_gpu");
    }
    status = __AwaitReply(run, "describe_gpu", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_v3d_describe_gpu_result(__Client(run), &message.Base, &answer, &run->Gpu) != 0) {
        return __ReadFailed(run, "describe_gpu", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallGetResourceLimits(
    _In_  struct V3dTestRun*                 run,
    _Out_ struct ctt_graphicsresourcelimits* limitsOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_get_resource_limits(__Client(run), &message.Base, &run->Session) != 0) {
        return __SendFailed(run, "get_resource_limits");
    }
    status = __AwaitReply(run, "get_resource_limits", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_get_resource_limits_result(__Client(run), &message.Base, &answer, limitsOut) != 0) {
        return __ReadFailed(run, "get_resource_limits", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallGetJobLimits(
    _In_  struct V3dTestRun*            run,
    _Out_ struct ctt_graphicsjoblimits* limitsOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_get_job_limits(__Client(run), &message.Base, &run->Session) != 0) {
        return __SendFailed(run, "get_job_limits");
    }
    status = __AwaitReply(run, "get_job_limits", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_get_job_limits_result(__Client(run), &message.Base, &answer, limitsOut) != 0) {
        return __ReadFailed(run, "get_job_limits", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallCreateContext(
    _InOut_ struct V3dTestRun* run,
    _In_    uint64_t           creationId)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_create_context(__Client(run), &message.Base, &run->Session, creationId, 0) != 0) {
        return __SendFailed(run, "create_context");
    }
    status = __AwaitReply(run, "create_context", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_create_context_result(__Client(run), &message.Base, &answer, &run->Context) != 0) {
        return __ReadFailed(run, "create_context", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallCreateBuffer(
    _In_  struct V3dTestRun*            run,
    _In_  uint64_t                      creationId,
    _In_  uint64_t                      size,
    _Out_ struct ctt_graphicsobjectref* bufferOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_create_buffer(__Client(run), &message.Base, &run->Session, creationId, size) != 0) {
        return __SendFailed(run, "create_buffer");
    }
    status = __AwaitReply(run, "create_buffer", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_create_buffer_result(__Client(run), &message.Base, &answer, bufferOut) != 0) {
        return __ReadFailed(run, "create_buffer", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallImportBuffer(
    _In_  struct V3dTestRun*            run,
    _In_  uint64_t                      creationId,
    _In_  const struct sys_grant_token* token,
    _Out_ struct ctt_graphicsobjectref* bufferOut,
    _Out_ uint64_t*                     sizeOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_import_buffer(__Client(run), &message.Base, &run->Session, creationId, token) != 0) {
        return __SendFailed(run, "import_buffer");
    }
    status = __AwaitReply(run, "import_buffer", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_import_buffer_result(__Client(run), &message.Base, &answer, bufferOut, sizeOut) != 0) {
        return __ReadFailed(run, "import_buffer", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallCreateMapping(
    _In_  struct V3dTestRun*                  run,
    _In_  uint64_t                            creationId,
    _In_  const struct ctt_graphicsobjectref* buffer,
    _Out_ struct ctt_graphicsobjectref*       mappingOut,
    _Out_ struct ctt_graphicsmappinginfo*     infoOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_create_mapping(__Client(run), &message.Base, &run->Session, creationId, buffer) != 0) {
        return __SendFailed(run, "create_mapping");
    }
    status = __AwaitReply(run, "create_mapping", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_create_mapping_result(__Client(run), &message.Base, &answer, mappingOut, infoOut) != 0) {
        return __ReadFailed(run, "create_mapping", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallExportView(
    _In_  struct V3dTestRun*                  run,
    _In_  const struct ctt_graphicsobjectref* buffer,
    _In_  enum ctt_graphicsviewaccess         access,
    _Out_ struct sys_grant_token*             tokenOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;
    uint64_t             size;

    __Prepare(run, &message);
    if (ctt_graphics_export_buffer_view(__Client(run), &message.Base, &run->Session, buffer, access) != 0) {
        return __SendFailed(run, "export_buffer_view");
    }
    status = __AwaitReply(run, "export_buffer_view", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_export_buffer_view_result(__Client(run), &message.Base, &answer, tokenOut, &size) != 0) {
        return __ReadFailed(run, "export_buffer_view", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallSubmit(
    _In_  struct V3dTestRun*                       run,
    _In_  uint64_t                                 requestId,
    _In_  const struct ctt_graphicsv3dcommandlist* commands,
    _Out_ struct ctt_graphicsobjectref*            completionOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __BarrierBeforeJob();
    __Prepare(run, &message);
    if (ctt_graphics_v3d_submit_cl(__Client(run), &message.Base, &run->Session, V3D_TEST_EXTENSION_VERSION,
            &run->Context, requestId, commands) != 0) {
        return __SendFailed(run, "submit_cl");
    }
    status = __AwaitReply(run, "submit_cl", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_v3d_submit_cl_result(__Client(run), &message.Base, &answer, completionOut) != 0) {
        return __ReadFailed(run, "submit_cl", &message.Base);
    }
    return answer;
}

oserr_t
V3dCallWaitJobs(
    _In_ struct V3dTestRun* run,
    _In_ uint64_t           requestId,
    _In_ uint64_t           deadline)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_wait_jobs(__Client(run), &message.Base, &run->Session, requestId, deadline) != 0) {
        return __SendFailed(run, "wait_jobs");
    }
    status = __AwaitReply(run, "wait_jobs", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_wait_jobs_result(__Client(run), &message.Base, &answer) != 0) {
        return __ReadFailed(run, "wait_jobs", &message.Base);
    }

    // OS_EOK means every job up to the request ID ended, failed ones too.
    if (answer == OS_EOK) {
        __BarrierAfterJob();
    }
    return answer;
}

oserr_t
V3dCallWait(
    _In_  struct V3dTestRun*                  run,
    _In_  const struct ctt_graphicsobjectref* completion,
    _In_  uint64_t                            deadline,
    _Out_ oserr_t*                            resultOut)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (ctt_graphics_wait_completion(__Client(run), &message.Base, &run->Session, completion, deadline) != 0) {
        return __SendFailed(run, "wait_completion");
    }
    status = __AwaitReply(run, "wait_completion", &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (ctt_graphics_wait_completion_result(__Client(run), &message.Base, &answer, resultOut) != 0) {
        return __ReadFailed(run, "wait_completion", &message.Base);
    }

    // OS_EOK means the job ended, also when its result is an error.
    if (answer == OS_EOK) {
        __BarrierAfterJob();
    }
    return answer;
}

/**
 * The release calls that name the session and one object all have the same
 * shape, so one function runs them.
 * Name: The operation, for the log.
 * Send, Read: The generated request and result functions.
 */
struct __ReleaseCall {
    const char* Name;
    int         (*Send)(gracht_client_t*, struct gracht_message_context*, const struct ctt_graphicssessionref*,
                        const struct ctt_graphicsobjectref*);
    int         (*Read)(gracht_client_t*, struct gracht_message_context*, oserr_t*);
};

static const struct __ReleaseCall g_releaseContext = {
    "release_context", ctt_graphics_release_context, ctt_graphics_release_context_result
};
static const struct __ReleaseCall g_releaseBuffer = {
    "release_buffer", ctt_graphics_release_buffer, ctt_graphics_release_buffer_result
};
static const struct __ReleaseCall g_releaseMapping = {
    "release_mapping", ctt_graphics_release_mapping, ctt_graphics_release_mapping_result
};
static const struct __ReleaseCall g_releaseCompletion = {
    "release_completion", ctt_graphics_release_completion, ctt_graphics_release_completion_result
};

static oserr_t
__Release(
    _In_ struct V3dTestRun*                  run,
    _In_ const struct __ReleaseCall*         call,
    _In_ const struct ctt_graphicsobjectref* object)
{
    union V3dTestMessage message;
    oserr_t              answer;
    oserr_t              status;

    __Prepare(run, &message);
    if (call->Send(__Client(run), &message.Base, &run->Session, object) != 0) {
        return __SendFailed(run, call->Name);
    }
    status = __AwaitReply(run, call->Name, &message.Base);
    if (status != OS_EOK) {
        return status;
    }
    if (call->Read(__Client(run), &message.Base, &answer) != 0) {
        return __ReadFailed(run, call->Name, &message.Base);
    }
    return answer;
}

oserr_t
V3dCallRelease(
    _In_ struct V3dTestRun*          run,
    _In_ const struct V3dTestObject* object)
{
    switch (object->Kind) {
        case V3dTestObjectCompletion:
            return __Release(run, &g_releaseCompletion, &object->Reference);
        case V3dTestObjectMapping:
            return __Release(run, &g_releaseMapping, &object->Reference);
        case V3dTestObjectBuffer:
            return __Release(run, &g_releaseBuffer, &object->Reference);
        case V3dTestObjectContext:
            return __Release(run, &g_releaseContext, &object->Reference);
        case V3dTestObjectSession:
            return V3dCallClose(run);
    }
    ERROR("%s: release: an object of unknown kind %u", run->Result.Prefix, (uint32_t)object->Kind);
    return OS_EINVALPARAMS;
}
