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
 * V3D board test: the result, the shared steps, the job time and the
 * release. See test_run.h.
 */

#include <ddk/utils.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "test_calls.h"

// Feature bits of the device description (graphics_types.gr): managed
// buffers, GPU mappings, client views.
#define V3D_TEST_FEATURE_BUFFERS      (UINT64_C(1) << 0)
#define V3D_TEST_FEATURE_MAPPINGS     (UINT64_C(1) << 1)
#define V3D_TEST_FEATURE_CLIENT_VIEWS (UINT64_C(1) << 2)
#define V3D_TEST_FEATURES_NEEDED \
    (V3D_TEST_FEATURE_BUFFERS | V3D_TEST_FEATURE_MAPPINGS | V3D_TEST_FEATURE_CLIENT_VIEWS)

// Feature bit 3 of the device description (graphics.gr): client views need
// no CPU access calls. Not needed, it only picks enum V3dTestViewRule.
#define V3D_TEST_FEATURE_VIEWS_ANY_TIME (UINT64_C(1) << 3)

// Feature bits of describe_gpu (graphics_v3d.gr): bit 0 for command list
// jobs, bit 9 for session jobs.
#define V3D_TEST_GPU_FEATURE_COMMAND_LISTS (UINT64_C(1) << 0)
#define V3D_TEST_GPU_FEATURE_SESSION_JOBS  (UINT64_C(1) << 9)

// Flags bit 0 of submit_cl (graphics_v3d.gr): the job is a session job.
#define V3D_TEST_FLAG_SESSION_JOB 1U

// The creation ID of the one context of a run.
#define V3D_TEST_CONTEXT_ID 1U

// Nanoseconds in a microsecond, for the job times in the output.
#define V3D_TEST_NS_PER_US 1000U

static const char* g_stepNames[V3dTestStepCount] = {
    [V3dTestStepFindDevice]     = "find-device",
    [V3dTestStepDescribeDevice] = "describe-device",
    [V3dTestStepOpenSession]    = "open-session",
    [V3dTestStepDescribeGpu]    = "describe-gpu",
    [V3dTestStepVersion]        = "version",
    [V3dTestStepLimits]         = "limits",
    [V3dTestStepCreateContext]  = "create-context",
    [V3dTestStepFill]           = "fill",
    [V3dTestStepCreateBuffers]  = "create-buffers",
    [V3dTestStepMapBuffers]     = "map-buffers",
    [V3dTestStepWriteList]      = "write-list",
    [V3dTestStepWriteBuffers]   = "write-buffers",
    [V3dTestStepHang]           = "hang",
    [V3dTestStepBusy]           = "busy",
    [V3dTestStepSubmit]         = "submit",
    [V3dTestStepWait]           = "wait",
    [V3dTestStepJob]            = "job",
    [V3dTestStepEvict]          = "evict",
    [V3dTestStepViewCache]      = "view-cache",
    [V3dTestStepReadBack]       = "read-back",
    [V3dTestStepCompare]        = "compare",
    [V3dTestStepRelease]        = "release"
};

/////////////////////////////////////////////////////////////////////////////
// The result.

void
V3dTestResultInit(
    _Out_ struct V3dTestResult* result,
    _In_  const char*           prefix)
{
    memset(result, 0, sizeof(*result));
    result->Prefix = prefix;
}

const char*
V3dTestStepName(
    _In_ enum V3dTestStep step)
{
    if (step >= V3dTestStepCount) {
        return "unknown";
    }
    return g_stepNames[step];
}

void
V3dTestFail(
    _InOut_ struct V3dTestResult* result,
    _In_    enum V3dTestStep      step,
    _In_    oserr_t               status,
    _In_    const char*           format,
    ...)
{
    char    reason[V3D_TEST_REASON_BYTES];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(reason, sizeof(reason), format, arguments);
    va_end(arguments);

    // Every failure is logged. Only the first one is kept for the summary.
    ERROR("%s: %s: %s", result->Prefix, V3dTestStepName(step), reason);
    if (result->Verdict == V3dTestFailed) {
        return;
    }
    result->Verdict = V3dTestFailed;
    result->Step = step;
    result->Status = status;
    memcpy(result->Reason, reason, sizeof(reason));
}

void
V3dTestSummary(
    _In_  const struct V3dTestResult* result,
    _Out_ char*                       buffer,
    _In_  size_t                      size)
{
    if (result->Verdict == V3dTestPassed) {
        snprintf(buffer, size, "%s: PASS", result->Prefix);
    } else if (result->Verdict == V3dTestFailed) {
        snprintf(buffer, size, "%s: FAIL at %s: %s", result->Prefix, V3dTestStepName(result->Step),
                 result->Reason);
    } else {
        snprintf(buffer, size, "%s: FAIL at %s: the run ended without a result", result->Prefix,
                 V3dTestStepName(V3dTestStepRelease));
    }
}

/////////////////////////////////////////////////////////////////////////////
// The objects a run holds.

void
V3dTestRunInit(
    _Out_ struct V3dTestRun*             run,
    _In_  const char*                    prefix,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    memset(run, 0, sizeof(*run));
    V3dTestResultInit(&run->Result, prefix);
    run->Transport = transport;
    run->WaitNs = waitNs;
    run->NextBufferId = 1;
    run->NextMappingId = 1;
    run->NextRequestId = 1;
}

/**
 * @brief Adds an object to the end of what the run holds. The table has
 * room for every object of the largest test (V3D_TEST_MAX_HELD), so a full
 * table is a mistake of the program. It is logged, and the object is then
 * left to the session close.
 * @return OS_EOK, or OS_EBUFFER when the table is full.
 */
static oserr_t
__Hold(
    _InOut_ struct V3dTestRun*                  run,
    _In_    enum V3dTestObjectKind              kind,
    _In_    const struct ctt_graphicsobjectref* reference,
    _In_    const char*                         name)
{
    struct V3dTestObject* object;

    if (run->HeldCount >= V3D_TEST_MAX_HELD) {
        ERROR("%s: more than %u objects are held, the %s is left to the session close", run->Result.Prefix,
              V3D_TEST_MAX_HELD, name);
        return OS_EBUFFER;
    }
    object = &run->Held[run->HeldCount++];
    object->Kind = kind;
    if (reference != NULL) {
        object->Reference = *reference;
    }
    snprintf(object->Name, sizeof(object->Name), "%s", name);
    return OS_EOK;
}

/**
 * @brief Whether a release answered as expected. A context or a session
 * whose job did not end yet answers OS_EBUSY: the driver ends the job, and
 * then finishes the release itself.
 */
static bool
__ReleaseAccepted(
    _In_ const struct V3dTestRun* run,
    _In_ oserr_t                  status)
{
    return status == OS_EOK || (status == OS_EBUSY && run->Job == V3dTestJobPending);
}

/**
 * @brief Closes the session handle of the run, after the driver closed the
 * session. When the close was busy or failed, the end of the handle tells the
 * driver to end the session.
 */
static oserr_t
__ReleaseSessionHandle(
    _InOut_ struct V3dTestRun* run)
{
    oserr_t status;

    status = OSHandleRelease(&run->SessionHandle);
    if (status != OS_EOK) {
        ERROR("%s: release: closing the session handle failed: %u", run->Result.Prefix, status);
    }
    return status;
}

/**
 * @brief Lets go of the last object the run holds, and removes it from the
 * table whatever the driver answered. The session handle goes with the
 * session.
 */
static oserr_t
__ReleaseLast(
    _InOut_ struct V3dTestRun* run)
{
    const struct V3dTestObject* object = &run->Held[run->HeldCount - 1U];
    oserr_t                     handleStatus;
    oserr_t                     status;

    status = V3dCallRelease(run, object);
    if (object->Kind == V3dTestObjectSession) {
        handleStatus = __ReleaseSessionHandle(run);
        if (status == OS_EOK) {
            status = handleStatus;
        }
    }
    run->HeldCount--;
    return status;
}

void
V3dTestReleaseAll(
    _InOut_ struct V3dTestRun* run)
{
    char    name[V3D_TEST_NAME_BYTES];
    oserr_t status;

    while (run->HeldCount > 0) {
        memcpy(name, run->Held[run->HeldCount - 1U].Name, sizeof(name));
        status = __ReleaseLast(run);
        if (!__ReleaseAccepted(run, status)) {
            run->ReleaseFailures++;
            V3dTestFail(&run->Result, V3dTestStepRelease, status, "releasing the %s answered %u", name, status);
        } else if (status == OS_EBUSY) {
            NOTICE("%s: release: the %s is busy with the job, the driver finishes it after the job",
                   run->Result.Prefix, name);
        } else {
            NOTICE("%s: release: %s ok", run->Result.Prefix, name);
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// The first steps.

static oserr_t
__DescribeDeviceStep(
    _InOut_ struct V3dTestRun* run)
{
    const struct ctt_graphicsdeviceinfo* device = &run->Device;
    oserr_t                              status;

    status = V3dCallGetDevice(run, &run->Device);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepDescribeDevice, status, "get_device answered %u", status);
        return status;
    }
    NOTICE("%s: describe-device: ok, device %u, backend %u, extension version %u, features 0x%llx",
           run->Result.Prefix, device->DeviceId, (uint32_t)device->Backend, device->ExtensionVersion,
           (unsigned long long)device->Features);

    if (device->Backend != CTT_GRAPHICSBACKEND_V3D) {
        V3dTestFail(&run->Result, V3dTestStepDescribeDevice, OS_ENOTSUPPORTED,
                    "the device is backend %u, not V3D", (uint32_t)device->Backend);
        return OS_ENOTSUPPORTED;
    }
    if (device->ExtensionVersion < V3D_TEST_EXTENSION_VERSION) {
        V3dTestFail(&run->Result, V3dTestStepDescribeDevice, OS_ENOTSUPPORTED,
                    "the driver has no V3D extension (version %u)", device->ExtensionVersion);
        return OS_ENOTSUPPORTED;
    }
    if ((device->Features & V3D_TEST_FEATURES_NEEDED) != V3D_TEST_FEATURES_NEEDED) {
        V3dTestFail(&run->Result, V3dTestStepDescribeDevice, OS_ENOTSUPPORTED,
                    "the driver lacks buffers, mappings or client views (features 0x%llx)",
                    (unsigned long long)device->Features);
        return OS_ENOTSUPPORTED;
    }

    // The views follow the rule the driver states, as Mesa's device layer
    // does (enum V3dTestViewRule).
    if ((device->Features & V3D_TEST_FEATURE_VIEWS_ANY_TIME) != 0) {
        run->Views = V3dTestViewsAnyTime;
        NOTICE("%s: describe-device: feature bit 3 is set, the views make no CPU access calls",
               run->Result.Prefix);
    } else {
        run->Views = V3dTestViewsWithAccessCalls;
        NOTICE("%s: describe-device: feature bit 3 is clear, the views make CPU access calls",
               run->Result.Prefix);
    }
    return OS_EOK;
}

/**
 * @brief Imports the token of the session handle from the reply of open.
 * @return OS_EOK, or the error, which the result names.
 */
static oserr_t
__ImportSessionHandle(
    _InOut_ struct V3dTestRun*            run,
    _In_    const struct sys_grant_token* wireToken)
{
    GrantToken_t token;
    oserr_t      status;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepOpenSession, status, "the session token (export %u) is not valid: %u",
                    wireToken->export_id, status);
        return status;
    }
    status = OSHandleImport(&token, &run->SessionHandle);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepOpenSession, status, "importing the session token (export %u) "
                    "returned %u", wireToken->export_id, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__OpenSessionStep(
    _InOut_ struct V3dTestRun* run)
{
    struct sys_grant_token token = { 0 };
    oserr_t                closeStatus;
    oserr_t                status;

    status = V3dCallOpen(run, V3D_TEST_FEATURES_NEEDED, &token);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepOpenSession, status, "open answered %u", status);
        return status;
    }

    // A session without its handle would stay in the driver after the
    // program ended, so it is closed again.
    status = __ImportSessionHandle(run, &token);
    if (status != OS_EOK) {
        closeStatus = V3dCallClose(run);
        if (closeStatus != OS_EOK) {
            ERROR("%s: open-session: closing the session without a handle answered %u", run->Result.Prefix,
                  closeStatus);
        }
        return status;
    }
    status = __Hold(run, V3dTestObjectSession, NULL, "session");
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepOpenSession, status, "the session cannot be held");
        return status;
    }
    NOTICE("%s: open-session: ok, session handle %u imported", run->Result.Prefix, run->SessionHandle.ID);
    return OS_EOK;
}

static oserr_t
__DescribeGpuStep(
    _InOut_ struct V3dTestRun* run)
{
    const struct ctt_graphicsv3dinfo* gpu = &run->Gpu;
    oserr_t                           status;

    status = V3dCallDescribeGpu(run);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepDescribeGpu, status, "describe_gpu answered %u", status);
        return status;
    }

    // The version fields, as Mesa reads them (graphics_v3d.gr lists where):
    // the major version in CORE0_IDENT0 bits 24 to 31, the minor version in
    // CORE0_IDENT1 bits 0 to 3, the revision in HUB_IDENT3 bits 8 to 15.
    NOTICE("%s: describe-gpu: ok, V3D %u.%u revision %u, CORE0_IDENT0 0x%08x CORE0_IDENT1 0x%08x "
           "HUB_IDENT1 0x%08x HUB_IDENT3 0x%08x, features 0x%llx", run->Result.Prefix,
           (gpu->Core0Ident0 >> 24) & 0xFFU, gpu->Core0Ident1 & 0xFU, (gpu->HubIdent3 >> 8) & 0xFFU,
           gpu->Core0Ident0, gpu->Core0Ident1, gpu->HubIdent1, gpu->HubIdent3,
           (unsigned long long)gpu->Features);

    if ((gpu->Features & V3D_TEST_GPU_FEATURE_COMMAND_LISTS) == 0) {
        V3dTestFail(&run->Result, V3dTestStepDescribeGpu, OS_ENOTSUPPORTED,
                    "the driver does not run command list jobs (features 0x%llx)",
                    (unsigned long long)gpu->Features);
        return OS_ENOTSUPPORTED;
    }
    if (run->Form != V3dTestJobFormSession) {
        return OS_EOK;
    }
    if ((gpu->Features & V3D_TEST_GPU_FEATURE_SESSION_JOBS) == 0) {
        V3dTestFail(&run->Result, V3dTestStepDescribeGpu, OS_ENOTSUPPORTED,
                    "feature bit 9 is clear (features 0x%llx), the driver offers list jobs only",
                    (unsigned long long)gpu->Features);
        return OS_ENOTSUPPORTED;
    }
    NOTICE("%s: describe-gpu: ok, feature bit 9 is set, the driver offers session jobs", run->Result.Prefix);
    return OS_EOK;
}

oserr_t
V3dTestOpen(
    _InOut_ struct V3dTestRun* run)
{
    oserr_t status;

    status = __DescribeDeviceStep(run);
    if (status != OS_EOK) {
        return status;
    }
    status = __OpenSessionStep(run);
    if (status != OS_EOK) {
        return status;
    }
    return __DescribeGpuStep(run);
}

uint32_t
V3dTestVersionFromIdentity(
    _In_ uint32_t core0Ident0,
    _In_ uint32_t core0Ident1)
{
    uint32_t major = (core0Ident0 >> 24) & 0xFFU;
    uint32_t minor = core0Ident1 & 0xFU;

    if ((major == 4 && minor == 2) || (major == 7 && minor == 1)) {
        return major * 10U + minor;
    }
    return 0;
}

oserr_t
V3dTestCreateContext(
    _InOut_ struct V3dTestRun* run)
{
    oserr_t status;

    status = V3dCallCreateContext(run, V3D_TEST_CONTEXT_ID);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepCreateContext, status, "create_context answered %u", status);
        return status;
    }
    status = __Hold(run, V3dTestObjectContext, &run->Context, "context");
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepCreateContext, status, "the context cannot be held");
        return status;
    }
    NOTICE("%s: create-context: ok", run->Result.Prefix);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Buffers and mappings.

oserr_t
V3dTestCreateBuffer(
    _InOut_ struct V3dTestRun*            run,
    _In_    uint64_t                      size,
    _In_    const char*                   name,
    _Out_   struct ctt_graphicsobjectref* bufferOut)
{
    char    heldName[V3D_TEST_NAME_BYTES];
    oserr_t status;

    status = V3dCallCreateBuffer(run, run->NextBufferId, size, bufferOut);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepCreateBuffers, status, "create_buffer for the %s answered %u", name,
                    status);
        return status;
    }
    run->NextBufferId++;
    snprintf(heldName, sizeof(heldName), "%s buffer", name);
    status = __Hold(run, V3dTestObjectBuffer, bufferOut, heldName);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepCreateBuffers, status, "the %s cannot be held", heldName);
    }
    return status;
}

oserr_t
V3dTestImportBuffer(
    _InOut_ struct V3dTestRun*            run,
    _In_    const struct sys_grant_token* token,
    _In_    const char*                   name,
    _Out_   struct ctt_graphicsobjectref* bufferOut,
    _Out_   uint64_t*                     sizeOut)
{
    char    heldName[V3D_TEST_NAME_BYTES];
    oserr_t status;

    // An import takes its creation ID from the sequence of create_buffer.
    status = V3dCallImportBuffer(run, run->NextBufferId, token, bufferOut, sizeOut);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepCreateBuffers, status, "import_buffer for the %s answered %u", name,
                    status);
        return status;
    }
    run->NextBufferId++;
    snprintf(heldName, sizeof(heldName), "%s buffer", name);
    status = __Hold(run, V3dTestObjectBuffer, bufferOut, heldName);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepCreateBuffers, status, "the %s cannot be held", heldName);
    }
    return status;
}

oserr_t
V3dTestCreateMapping(
    _InOut_ struct V3dTestRun*                  run,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    uint64_t                            size,
    _In_    const char*                         name,
    _Out_   struct ctt_graphicsobjectref*       mappingOut,
    _Out_   uint32_t*                           addressOut)
{
    struct ctt_graphicsmappinginfo info;
    char                           heldName[V3D_TEST_NAME_BYTES];
    oserr_t                        status;

    status = V3dCallCreateMapping(run, run->NextMappingId, buffer, mappingOut, &info);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepMapBuffers, status, "create_mapping for the %s answered %u", name,
                    status);
        return status;
    }
    run->NextMappingId++;
    snprintf(heldName, sizeof(heldName), "%s mapping", name);
    status = __Hold(run, V3dTestObjectMapping, mappingOut, heldName);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepMapBuffers, status, "the %s cannot be held", heldName);
        return status;
    }

    if (info.Address == 0 || info.Address > UINT32_MAX || size > UINT32_MAX - info.Address + 1U) {
        V3dTestFail(&run->Result, V3dTestStepMapBuffers, OS_EINVALPARAMS,
                    "the %s mapping at 0x%llx does not fit in 32 bit GPU addresses", name,
                    (unsigned long long)info.Address);
        return OS_EINVALPARAMS;
    }
    *addressOut = (uint32_t)info.Address;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Jobs.

void
V3dTestSetJobForm(
    _In_    const struct V3dTestRun*           run,
    _InOut_ struct ctt_graphicsv3dcommandlist* commands)
{
    if (run->Form == V3dTestJobFormSession) {
        commands->Accesses_count = 0;
        commands->Flags = V3D_TEST_FLAG_SESSION_JOB;
    } else {
        commands->Flags = 0;
    }
}

/**
 * @brief Sends a job and holds its completion. Records nothing in the
 * result, so the measurement can use it too. A completion that cannot be
 * held is left to the session close, and the job counts as pending.
 */
static oserr_t
__Submit(
    _InOut_ struct V3dTestRun*                       run,
    _In_    const struct ctt_graphicsv3dcommandlist* commands)
{
    uint64_t requestId = run->NextRequestId;
    oserr_t  status;

    run->SubmittedAt = run->Transport->Now(run->Transport->Context);
    status = V3dCallSubmit(run, requestId, commands, &run->Completion);
    if (status != OS_EOK) {
        return status;
    }
    run->NextRequestId++;
    run->Job = V3dTestJobPending;
    return __Hold(run, V3dTestObjectCompletion, &run->Completion, "completion");
}

oserr_t
V3dTestWaitJob(
    _InOut_ struct V3dTestRun* run,
    _In_    uint64_t           waitNs,
    _Out_   oserr_t*           resultOut)
{
    uint64_t deadline = run->Transport->Now(run->Transport->Context) + waitNs;
    oserr_t  status;

    *resultOut = OS_EOK;
    status = V3dCallWait(run, &run->Completion, deadline, resultOut);
    if (status != OS_EOK) {
        return status;
    }
    run->Job = V3dTestJobEnded;
    run->JobNs = run->Transport->Now(run->Transport->Context) - run->SubmittedAt;
    return OS_EOK;
}

oserr_t
V3dTestSubmit(
    _InOut_ struct V3dTestRun*                       run,
    _In_    const struct ctt_graphicsv3dcommandlist* commands)
{
    oserr_t status;

    status = __Submit(run, commands);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepSubmit, status, "submit_cl answered %u", status);
    }
    return status;
}

oserr_t
V3dTestWait(
    _InOut_ struct V3dTestRun* run)
{
    oserr_t result;
    oserr_t status;

    status = V3dTestWaitJob(run, run->WaitNs, &result);
    if (status == OS_ETIMEOUT) {
        V3dTestFail(&run->Result, V3dTestStepWait, status, "the job did not end within %llu ms",
                    (unsigned long long)(run->WaitNs / 1000000U));
        return status;
    }
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepWait, status, "wait_completion answered %u", status);
        return status;
    }
    if (result != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepJob, result, "the job ended with error %u", result);
        return result;
    }
    NOTICE("%s: wait: ok, the job ended", run->Result.Prefix);
    NOTICE("%s: job: ok", run->Result.Prefix);
    NOTICE("%s: job: it ended %llu us after it was sent", run->Result.Prefix,
           (unsigned long long)(run->JobNs / V3D_TEST_NS_PER_US));
    return OS_EOK;
}

oserr_t
V3dTestWaitJobs(
    _InOut_ struct V3dTestRun* run)
{
    uint64_t newest = run->NextRequestId - 1U;
    uint64_t deadline;
    oserr_t  status;

    if (run->Job != V3dTestJobPending || newest == 0) {
        V3dTestFail(&run->Result, V3dTestStepWait, OS_EINVALPARAMS, "no job was sent to wait for");
        return OS_EINVALPARAMS;
    }
    deadline = run->Transport->Now(run->Transport->Context) + run->WaitNs;
    status = V3dCallWaitJobs(run, newest, deadline);
    if (status == OS_ETIMEOUT) {
        V3dTestFail(&run->Result, V3dTestStepWait, status, "the jobs up to request %llu did not end within %llu ms",
                    (unsigned long long)newest, (unsigned long long)(run->WaitNs / 1000000U));
        return status;
    }
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepWait, status, "wait_jobs answered %u", status);
        return status;
    }
    run->Job = V3dTestJobEnded;
    run->JobNs = run->Transport->Now(run->Transport->Context) - run->SubmittedAt;
    NOTICE("%s: wait: ok, every job up to request %llu ended %llu us after the last one was sent",
           run->Result.Prefix, (unsigned long long)newest, (unsigned long long)(run->JobNs / V3D_TEST_NS_PER_US));
    return OS_EOK;
}

/**
 * @brief Sends one job of the measurement, waits for it and lets go of its
 * completion. A job that did not end stays pending for the release.
 * @return OS_EOK with the time in timeNsOut, or the first error.
 */
static oserr_t
__TimeOneJob(
    _InOut_ struct V3dTestRun*                       run,
    _In_    const struct ctt_graphicsv3dcommandlist* commands,
    _Out_   uint64_t*                                timeNsOut)
{
    oserr_t result;
    oserr_t waited;
    oserr_t status;

    status = __Submit(run, commands);
    if (status != OS_EOK) {
        WARNING("%s: timing: submit_cl answered %u", run->Result.Prefix, status);
        return status;
    }
    waited = V3dTestWaitJob(run, run->WaitNs, &result);
    status = __ReleaseLast(run);
    if (waited != OS_EOK) {
        WARNING("%s: timing: the wait answered %u", run->Result.Prefix, waited);
        return waited;
    }
    if (result != OS_EOK) {
        WARNING("%s: timing: the job ended with error %u", run->Result.Prefix, result);
        return result;
    }
    if (status != OS_EOK) {
        WARNING("%s: timing: releasing the completion answered %u", run->Result.Prefix, status);
        return status;
    }
    *timeNsOut = run->JobNs;
    return OS_EOK;
}

/** Sorts the measured times, shortest first. */
static void
__SortTimes(
    _InOut_ uint64_t* times,
    _In_    uint32_t  count)
{
    uint64_t moved;
    uint32_t i;
    uint32_t j;

    for (i = 1; i < count; i++) {
        moved = times[i];
        for (j = i; j > 0 && times[j - 1U] > moved; j--) {
            times[j] = times[j - 1U];
        }
        times[j] = moved;
    }
}

void
V3dTestTimeJobs(
    _InOut_ struct V3dTestRun*                       run,
    _In_    const struct ctt_graphicsv3dcommandlist* commands,
    _In_    uint32_t                                 count)
{
    uint64_t times[V3D_TEST_MAX_TIMED_JOBS];
    uint64_t median;
    uint32_t i;

    if (count == 0 || count > V3D_TEST_MAX_TIMED_JOBS) {
        WARNING("%s: timing: %u jobs asked for, between 1 and %u can be timed", run->Result.Prefix, count,
                V3D_TEST_MAX_TIMED_JOBS);
        return;
    }
    for (i = 0; i < count; i++) {
        if (__TimeOneJob(run, commands, &times[i]) != OS_EOK) {
            WARNING("%s: timing: stopped after %u of %u jobs, no times are reported", run->Result.Prefix, i,
                    count);
            return;
        }
    }

    __SortTimes(times, count);
    median = (count % 2U) != 0 ? times[count / 2U] : (times[count / 2U - 1U] + times[count / 2U]) / 2U;
    run->Timing.Count = count;
    run->Timing.ShortestNs = times[0];
    run->Timing.MedianNs = median;
    run->Timing.LongestNs = times[count - 1U];
    // Two lines, so neither comes near the 255 bytes the system log keeps of
    // a message (OSKERNELLOG_MESSAGE_MAX).
    NOTICE("%s: timing: %u jobs, submit to end: shortest %llu us, median %llu us, longest %llu us",
           run->Result.Prefix, count, (unsigned long long)(run->Timing.ShortestNs / V3D_TEST_NS_PER_US),
           (unsigned long long)(run->Timing.MedianNs / V3D_TEST_NS_PER_US),
           (unsigned long long)(run->Timing.LongestNs / V3D_TEST_NS_PER_US));
    NOTICE("%s: timing: a time is the wait for the job to start plus the wait for its end to be seen. Each is "
           "short when the driver acts at once and up to 10 ms when it waits for its timer.", run->Result.Prefix);
}

/////////////////////////////////////////////////////////////////////////////
// The program's last line.

enum V3dTestVerdict
V3dTestVerdictLine(
    _In_  const struct V3dTestResult* const* results,
    _In_  const char* const*                 names,
    _In_  uint32_t                           count,
    _Out_ char*                              buffer,
    _In_  size_t                             size)
{
    size_t   used;
    uint32_t failed = 0;
    uint32_t i;

    used = (size_t)snprintf(buffer, size, "v3d-test: FAIL (");
    for (i = 0; i < count; i++) {
        if (results[i]->Verdict == V3dTestPassed) {
            continue;
        }
        // A name that does not fit is cut, and the line stays terminated.
        if (used < size) {
            used += (size_t)snprintf(buffer + used, size - used, "%s%s", failed == 0 ? "" : ", ", names[i]);
        }
        failed++;
    }
    if (failed == 0) {
        snprintf(buffer, size, "v3d-test: PASS");
        return V3dTestPassed;
    }
    if (used < size) {
        snprintf(buffer + used, size - used, ")");
    }
    return V3dTestFailed;
}
