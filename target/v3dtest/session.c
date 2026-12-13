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
 * V3D board test, the session job tests: the steps. session.h gives the
 * order of the steps of each test and what each test shows.
 *
 * The steps on one target (struct V3dSessionTarget) are shared: create and
 * map the target and its list buffer, write the clear lists through a client
 * view, submit the clear job in the form of the run, and read the target
 * back. The tests differ in how many targets they use, how many other
 * buffers the session holds, and when the lists are written.
 */

#include <ddk/utils.h>
#include <stdio.h>
#include <string.h>

#include "session.h"
#include "test_calls.h"
#include "test_views.h"

// The prefixes of the lines of the tests.
#define V3D_SESSION_CLEAR_PREFIX "v3d-session-clear"
#define V3D_SESSION_BUSY_PREFIX  "v3d-session-write-while-busy"
#define V3D_SESSION_MANY_PREFIX  "v3d-session-many-buffers"

// Room for the name of a buffer of a target, for example "second target".
#define V3D_SESSION_NAME_BYTES 32U

// Nanoseconds in a microsecond, for the times in the output.
#define V3D_SESSION_NS_PER_US 1000U

/////////////////////////////////////////////////////////////////////////////
// The steps every session test takes first.

/**
 * @brief The first steps of every test, with the check of feature bit 9
 * (V3dTestOpen), then the version step.
 */
static oserr_t
__OpenAndVersion(
    _InOut_ struct V3dTestRun*    run,
    _Out_   enum V3dClearVersion* versionOut)
{
    const struct ctt_graphicsv3dinfo* gpu = &run->Gpu;
    oserr_t                           status;

    status = V3dTestOpen(run);
    if (status != OS_EOK) {
        return status;
    }
    *versionOut = (enum V3dClearVersion)V3dTestVersionFromIdentity(gpu->Core0Ident0, gpu->Core0Ident1);
    if (*versionOut == V3dClearVersionUnknown) {
        V3dTestFail(&run->Result, V3dTestStepVersion, OS_ENOTSUPPORTED,
                    "V3D %u.%u is neither 4.2 nor 7.1, no render list is known for it",
                    (gpu->Core0Ident0 >> 24) & 0xFFU, gpu->Core0Ident1 & 0xFU);
        return OS_ENOTSUPPORTED;
    }
    NOTICE("%s: version: ok, writing the render lists for V3D %u.%u", run->Result.Prefix,
           (uint32_t)*versionOut / 10U, (uint32_t)*versionOut % 10U);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The steps on one target.

/** Sets up a target before its steps run. */
static void
__TargetInit(
    _Out_ struct V3dSessionTarget* target,
    _In_  const char*              name,
    _In_  uint32_t                 color,
    _In_  uint32_t                 supertileRuns)
{
    memset(target, 0, sizeof(*target));
    target->Name = name;
    target->Color = color;
    target->SupertileRuns = supertileRuns;
}

/** The name of a buffer of a target in the output, for example "second list". */
static void
__BufferName(
    _In_  const struct V3dSessionTarget* target,
    _In_  const char*                    role,
    _Out_ char*                          name,
    _In_  size_t                         size)
{
    if (target->Name[0] == '\0') {
        snprintf(name, size, "%s", role);
    } else {
        snprintf(name, size, "%s %s", target->Name, role);
    }
}

/** The create-buffers step of a target: the target, then the list buffer. */
static oserr_t
__CreateTarget(
    _InOut_ struct V3dTestRun*       run,
    _InOut_ struct V3dSessionTarget* target)
{
    char    name[V3D_SESSION_NAME_BYTES];
    oserr_t status;

    __BufferName(target, "target", name, sizeof(name));
    status = V3dTestCreateBuffer(run, V3D_CLEAR_TARGET_BYTES, name, &target->Target);
    if (status != OS_EOK) {
        return status;
    }
    __BufferName(target, "list", name, sizeof(name));
    return V3dTestCreateBuffer(run, V3D_CLEAR_LIST_BYTES, name, &target->List);
}

/** The map-buffers step of a target. Logs both GPU addresses. */
static oserr_t
__MapTarget(
    _InOut_ struct V3dTestRun*       run,
    _InOut_ struct V3dSessionTarget* target)
{
    char    name[V3D_SESSION_NAME_BYTES];
    oserr_t status;

    __BufferName(target, "target", name, sizeof(name));
    status = V3dTestCreateMapping(run, &target->Target, V3D_CLEAR_TARGET_BYTES, name, &target->TargetMapping,
                                  &target->TargetAddress);
    if (status != OS_EOK) {
        return status;
    }
    __BufferName(target, "list", name, sizeof(name));
    status = V3dTestCreateMapping(run, &target->List, V3D_CLEAR_LIST_BYTES, name, &target->ListMapping,
                                  &target->ListAddress);
    if (status != OS_EOK) {
        return status;
    }
    __BufferName(target, "target", name, sizeof(name));
    NOTICE("%s: map-buffers: ok, %s at GPU address 0x%08x, its list at 0x%08x", run->Result.Prefix, name,
           target->TargetAddress, target->ListAddress);
    return OS_EOK;
}

/** Copies a target's lists into its mapped list buffer. Runs inside CPU write access. */
static oserr_t
__CopyLists(
    _In_ void*    context,
    _In_ uint8_t* bytes,
    _In_ size_t   length)
{
    const struct V3dSessionTarget* target = context;
    (void)length;

    memcpy(bytes, target->Lists.Bytes, V3D_CLEAR_LIST_BYTES);
    return OS_EOK;
}

/**
 * @brief The write-list step of a target: builds the lists that clear it to
 * its colour and writes them through a client view. CPU access ends before
 * the view closes. Logs nothing on success, so the write-while-busy test can
 * run it inside its quiet window. __LogTargetList gives the step's line.
 */
static oserr_t
__WriteTargetList(
    _InOut_ struct V3dTestRun*       run,
    _In_    enum V3dClearVersion     version,
    _InOut_ struct V3dSessionTarget* target)
{
    char    name[V3D_SESSION_NAME_BYTES];
    oserr_t status;

    status = V3dClearBuildLists(version, target->ListAddress, target->TargetAddress, target->Color,
                                target->SupertileRuns, &target->Lists);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepWriteList, status, "building the lists failed: %u", status);
        return status;
    }
    __BufferName(target, "list buffer", name, sizeof(name));
    return V3dTestWriteBuffer(run, V3dTestStepWriteList, &target->List, name, V3D_CLEAR_LIST_BYTES, __CopyLists,
                              target);
}

/** The line of a write-list step that passed (__WriteTargetList). */
static void
__LogTargetList(
    _In_ const struct V3dTestRun*       run,
    _In_ const struct V3dSessionTarget* target)
{
    char name[V3D_SESSION_NAME_BYTES];

    __BufferName(target, "list buffer", name, sizeof(name));
    NOTICE("%s: write-list: ok, the %s clears its target to 0x%08x, render list %u bytes, the supertile runs %u "
           "times", run->Result.Prefix, name, target->Color, target->Lists.RenderLength, target->SupertileRuns);
}

/**
 * @brief The submit step of a target: the clear job in the form of the run.
 * Its accesses, which only a list job keeps, name the list buffer with Read
 * and the target with Write.
 */
static oserr_t
__SubmitTarget(
    _InOut_ struct V3dTestRun*             run,
    _In_    const struct V3dSessionTarget* target)
{
    struct V3dClearJob job;

    memset(&job, 0, sizeof(job));
    job.Accesses[0].Mapping = target->ListMapping;
    job.Accesses[0].Mode = V3D_CLEAR_ACCESS_READ;
    job.Accesses[1].Mapping = target->TargetMapping;
    job.Accesses[1].Mode = V3D_CLEAR_ACCESS_WRITE;
    job.Commands.RenderingStart.Mapping = target->ListMapping;
    job.Commands.RenderingStart.Offset = V3D_CLEAR_RENDER_LIST_OFFSET;
    job.Commands.RenderingEnd.Mapping = target->ListMapping;
    job.Commands.RenderingEnd.Offset = V3D_CLEAR_RENDER_LIST_OFFSET + target->Lists.RenderLength;
    job.Commands.Accesses = job.Accesses;
    job.Commands.Accesses_count = 2;
    V3dTestSetJobForm(run, &job.Commands);
    return V3dTestSubmit(run, &job.Commands);
}

/**
 * What __CompareTarget checks.
 * Run: The run, for the result.
 * Target: The target, for its colour.
 */
struct __CompareContext {
    struct V3dTestRun*             Run;
    const struct V3dSessionTarget* Target;
};

/** Compares every pixel of a target with its colour. Runs inside CPU read access. */
static oserr_t
__CompareTarget(
    _In_ void*    context,
    _In_ uint8_t* pixels,
    _In_ size_t   length)
{
    const struct __CompareContext* compare = context;
    (void)length;

    return V3dClearComparePixels(&compare->Run->Result, pixels, compare->Target->Color);
}

/** The read-back and compare steps of a target. */
static oserr_t
__ReadTarget(
    _InOut_ struct V3dTestRun*             run,
    _In_    const struct V3dSessionTarget* target)
{
    struct __CompareContext compare = { run, target };
    char                    name[V3D_SESSION_NAME_BYTES];

    __BufferName(target, "target", name, sizeof(name));
    return V3dTestReadBuffer(run, &target->Target, name, V3D_CLEAR_TARGET_BYTES, __CompareTarget, &compare);
}

/**
 * @brief The steps from the write of the lists to the comparison, for the
 * one target of the session clear and the many-buffers tests.
 */
static oserr_t
__ClearOneTarget(
    _InOut_ struct V3dTestRun*       run,
    _In_    enum V3dClearVersion     version,
    _InOut_ struct V3dSessionTarget* target)
{
    oserr_t status;

    status = __WriteTargetList(run, version, target);
    if (status != OS_EOK) {
        return status;
    }
    __LogTargetList(run, target);
    status = __SubmitTarget(run, target);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: submit: ok, a session job of render list 0x%08x to 0x%08x, no access list", run->Result.Prefix,
           target->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET,
           target->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET + target->Lists.RenderLength);
    status = V3dTestWait(run);
    if (status != OS_EOK) {
        return status;
    }
    return __ReadTarget(run, target);
}

/////////////////////////////////////////////////////////////////////////////
// The session clear test.

static oserr_t
__SessionClearSteps(
    _InOut_ struct V3dSessionClear* clear)
{
    struct V3dTestRun* run = &clear->Run;
    oserr_t            status;

    status = __OpenAndVersion(run, &clear->Version);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateContext(run);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateTarget(run, &clear->Target);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: create-buffers: ok, target %u bytes, list %u bytes", run->Result.Prefix, V3D_CLEAR_TARGET_BYTES,
           V3D_CLEAR_LIST_BYTES);
    status = __MapTarget(run, &clear->Target);
    if (status != OS_EOK) {
        return status;
    }
    return __ClearOneTarget(run, clear->Version, &clear->Target);
}

void
V3dSessionClearRun(
    _Out_ struct V3dSessionClear*        clear,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    memset(clear, 0, sizeof(*clear));
    V3dTestRunInit(&clear->Run, V3D_SESSION_CLEAR_PREFIX, transport, waitNs);
    clear->Run.Form = V3dTestJobFormSession;
    __TargetInit(&clear->Target, "", V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE);

    if (__SessionClearSteps(clear) == OS_EOK) {
        clear->Run.Result.Verdict = V3dTestPassed;
    }
    V3dTestReleaseAll(&clear->Run);
}

/////////////////////////////////////////////////////////////////////////////
// The write-while-busy test.

/**
 * The first submit step: the first list V3D_SESSION_BUSY_JOBS times, without
 * waiting. Logs nothing on success, because it runs inside the quiet window.
 * __LogFirstJobs gives the step's line.
 */
static oserr_t
__SubmitFirstJobs(
    _InOut_ struct V3dSessionBusy* busy)
{
    struct V3dTestRun*             run = &busy->Run;
    const struct V3dSessionTarget* first = &busy->Targets[0];
    oserr_t                        status;

    while (busy->FirstJobCount < V3D_SESSION_BUSY_JOBS) {
        status = __SubmitTarget(run, first);
        if (status != OS_EOK) {
            return status;
        }
        // The run keeps the time of the newest submit, so the first one is
        // copied before the next submit replaces it.
        if (busy->FirstJobCount == 0) {
            busy->FirstSubmitAt = run->SubmittedAt;
        }
        busy->FirstJobs[busy->FirstJobCount++] = run->Completion;
    }
    return OS_EOK;
}

/** The line of the first submit step (__SubmitFirstJobs). */
static void
__LogFirstJobs(
    _In_ const struct V3dSessionBusy* busy)
{
    const struct V3dSessionTarget* first = &busy->Targets[0];

    NOTICE("%s: submit: ok, the first list %u times as session jobs, render list 0x%08x to 0x%08x, not waiting",
           busy->Run.Result.Prefix, busy->FirstJobCount, first->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET,
           first->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET + first->Lists.RenderLength);
}

/**
 * @brief Asks the driver whether the last first job is still pending, with a
 * wait whose deadline has passed already, so the driver answers at once:
 * OS_ETIMEOUT for a pending job, OS_EOK for one that ended. Logs nothing on
 * an answer, because the quiet window of the test ends only with it.
 * @param sinceFirstUsOut Receives the microseconds from the first submit to
 *                        the wait.
 * @return The driver's answer to the wait, or a transport error.
 */
static oserr_t
__AskLastFirstJob(
    _InOut_ struct V3dSessionBusy* busy,
    _Out_   uint64_t*              sinceFirstUsOut)
{
    struct V3dTestRun* run = &busy->Run;
    uint64_t           now = run->Transport->Now(run->Transport->Context);
    oserr_t            result;

    *sinceFirstUsOut = (now - busy->FirstSubmitAt) / V3D_SESSION_NS_PER_US;
    return V3dCallWait(run, &busy->FirstJobs[busy->FirstJobCount - 1U], now, &result);
}

/**
 * @brief The busy step: judges the answer of __AskLastFirstJob. The last
 * first job must still have been pending when the second list was written.
 * @param answer The driver's answer to the wait.
 * @param sinceFirstUs Microseconds from the first submit to the wait.
 * @return OS_EOK, or the failure, which the result names.
 */
static oserr_t
__BusyStep(
    _InOut_ struct V3dSessionBusy* busy,
    _In_    oserr_t                answer,
    _In_    uint64_t               sinceFirstUs)
{
    struct V3dTestRun* run = &busy->Run;

    if (answer == OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepBusy, OS_EOK,
                    "all %u first jobs had ended before the second list was written, %llu us after the first "
                    "submit, so this run wrote nothing while the GPU was busy", busy->FirstJobCount,
                    (unsigned long long)sinceFirstUs);
        return OS_EUNKNOWN;
    }
    if (answer != OS_ETIMEOUT) {
        V3dTestFail(&run->Result, V3dTestStepBusy, answer, "wait_completion answered %u", answer);
        return answer;
    }
    NOTICE("%s: busy: ok, the last first job was still pending when the second list was written, %llu us after "
           "the first submit", run->Result.Prefix, (unsigned long long)sinceFirstUs);
    return OS_EOK;
}

/**
 * @brief The job step of the first jobs. The second job has ended, and a
 * session job starts only after every earlier job of the session has ended,
 * so every first job must have ended without an error.
 */
static oserr_t
__FirstJobsEnded(
    _InOut_ struct V3dSessionBusy* busy)
{
    struct V3dTestRun* run = &busy->Run;
    uint64_t           now = run->Transport->Now(run->Transport->Context);
    oserr_t            result;
    oserr_t            status;
    uint32_t           i;

    for (i = 0; i < busy->FirstJobCount; i++) {
        status = V3dCallWait(run, &busy->FirstJobs[i], now, &result);
        if (status != OS_EOK) {
            V3dTestFail(&run->Result, V3dTestStepJob, status,
                        "first job %u had not ended after the second job, the wait answered %u", i + 1U, status);
            return status;
        }
        if (result != OS_EOK) {
            V3dTestFail(&run->Result, V3dTestStepJob, result, "first job %u ended with error %u", i + 1U, result);
            return result;
        }
    }
    NOTICE("%s: job: ok, all %u first jobs ended without an error", run->Result.Prefix, busy->FirstJobCount);
    return OS_EOK;
}

static oserr_t
__BusySteps(
    _InOut_ struct V3dSessionBusy* busy)
{
    struct V3dTestRun*       run = &busy->Run;
    struct V3dSessionTarget* first = &busy->Targets[0];
    struct V3dSessionTarget* second = &busy->Targets[1];
    uint64_t                 sinceFirstUs;
    oserr_t                  answer;
    oserr_t                  status;

    status = __OpenAndVersion(run, &busy->Version);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateContext(run);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateTarget(run, first);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateTarget(run, second);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: create-buffers: ok, two targets of %u bytes and two lists of %u bytes", run->Result.Prefix,
           V3D_CLEAR_TARGET_BYTES, V3D_CLEAR_LIST_BYTES);
    status = __MapTarget(run, first);
    if (status != OS_EOK) {
        return status;
    }
    status = __MapTarget(run, second);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteTargetList(run, busy->Version, first);
    if (status != OS_EOK) {
        return status;
    }
    __LogTargetList(run, first);

    // The order of the next steps is the test: the second list is written
    // while the first jobs may run, and sent without waiting. Nothing is
    // logged from the first submit until the driver has answered the busy
    // step's wait (the quiet window), because a log line can take longer
    // than the first jobs run: on a Raspberry Pi 4 on 2026-12-13 the two
    // lines that were logged there took 28.8 ms, and the first jobs had
    // ended before the busy step. The lines of the window follow its end,
    // in the order of the steps. A failure inside the window is logged at
    // once, the run is over then.
    status = __SubmitFirstJobs(busy);
    if (status != OS_EOK) {
        return status;
    }
    status = __WriteTargetList(run, busy->Version, second);
    if (status != OS_EOK) {
        return status;
    }
    answer = __AskLastFirstJob(busy, &sinceFirstUs);
    __LogFirstJobs(busy);
    __LogTargetList(run, second);
    status = __BusyStep(busy, answer, sinceFirstUs);
    if (status != OS_EOK) {
        return status;
    }
    status = __SubmitTarget(run, second);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: submit: ok, the second list as a session job, render list 0x%08x to 0x%08x, not waiting for the "
           "first jobs", run->Result.Prefix, second->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET,
           second->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET + second->Lists.RenderLength);

    status = V3dTestWait(run);
    if (status != OS_EOK) {
        return status;
    }
    // The wait measured the second job from its own submit. Counted from the
    // first submit instead, the line shows how long the GPU was kept busy.
    NOTICE("%s: job: the second job ended %llu us after the first submit was sent", run->Result.Prefix,
           (unsigned long long)((run->SubmittedAt + run->JobNs - busy->FirstSubmitAt) / V3D_SESSION_NS_PER_US));
    status = __FirstJobsEnded(busy);
    if (status != OS_EOK) {
        return status;
    }
    status = __ReadTarget(run, first);
    if (status != OS_EOK) {
        return status;
    }
    return __ReadTarget(run, second);
}

void
V3dSessionBusyRun(
    _Out_ struct V3dSessionBusy*         busy,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    memset(busy, 0, sizeof(*busy));
    V3dTestRunInit(&busy->Run, V3D_SESSION_BUSY_PREFIX, transport, waitNs);
    busy->Run.Form = V3dTestJobFormSession;
    __TargetInit(&busy->Targets[0], "first", V3D_CLEAR_COLOR, V3D_SESSION_BUSY_SUPERTILE_RUNS);
    __TargetInit(&busy->Targets[1], "second", V3D_SESSION_SECOND_COLOR, V3D_CLEAR_SUPERTILE_ONCE);

    if (__BusySteps(busy) == OS_EOK) {
        busy->Run.Result.Verdict = V3dTestPassed;
    }
    V3dTestReleaseAll(&busy->Run);
}

/////////////////////////////////////////////////////////////////////////////
// The many-buffers test.

/**
 * @brief The limits step: reads both limits and works out how many buffers
 * to map, one more than a job may name. Fails when the session cannot hold
 * them, or the run cannot.
 */
static oserr_t
__LimitsStep(
    _InOut_ struct V3dSessionMany* many)
{
    struct V3dTestRun*                       run = &many->Run;
    const struct ctt_graphicsresourcelimits* resources = &many->ResourceLimits;
    uint64_t                                 bytes;
    oserr_t                                  status;

    status = V3dCallGetJobLimits(run, &many->JobLimits);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepLimits, status, "get_job_limits answered %u", status);
        return status;
    }
    status = V3dCallGetResourceLimits(run, &many->ResourceLimits);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepLimits, status, "get_resource_limits answered %u", status);
        return status;
    }

    if (many->JobLimits.MaxAccesses == 0 || many->JobLimits.MaxAccesses >= V3D_TEST_MAX_BUFFERS) {
        V3dTestFail(&run->Result, V3dTestStepLimits, OS_ENOTSUPPORTED,
                    "a job may name %u buffers, the program can map between 2 and %u", many->JobLimits.MaxAccesses,
                    V3D_TEST_MAX_BUFFERS);
        return OS_ENOTSUPPORTED;
    }
    many->BufferCount = many->JobLimits.MaxAccesses + 1U;
    bytes = (uint64_t)(many->BufferCount - 2U) * V3D_SESSION_EXTRA_BUFFER_BYTES + V3D_CLEAR_TARGET_BYTES +
            V3D_CLEAR_LIST_BYTES;
    if (many->BufferCount > resources->MaxBuffers || bytes > resources->MaxSessionBytes) {
        V3dTestFail(&run->Result, V3dTestStepLimits, OS_ENOTSUPPORTED,
                    "the test needs %u buffers of %llu bytes in all, a session may hold %u buffers of %llu bytes",
                    many->BufferCount, (unsigned long long)bytes, resources->MaxBuffers,
                    (unsigned long long)resources->MaxSessionBytes);
        return OS_ENOTSUPPORTED;
    }
    NOTICE("%s: limits: ok, a job may name %u buffers and a session may hold %u, the test maps %u",
           run->Result.Prefix, many->JobLimits.MaxAccesses, resources->MaxBuffers, many->BufferCount);
    return OS_EOK;
}

/**
 * @brief The create-buffers and map-buffers steps: the extra buffers of one
 * page, then the target and its list buffer. Each extra buffer is mapped
 * right after it is created.
 */
static oserr_t
__CreateManyBuffers(
    _InOut_ struct V3dSessionMany* many)
{
    struct V3dTestRun*           run = &many->Run;
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    char                         name[V3D_SESSION_NAME_BYTES];
    uint32_t                     address;
    uint32_t                     i;
    oserr_t                      status;

    for (i = 0; i < many->BufferCount - 2U; i++) {
        snprintf(name, sizeof(name), "extra %u", i);
        status = V3dTestCreateBuffer(run, V3D_SESSION_EXTRA_BUFFER_BYTES, name, &buffer);
        if (status != OS_EOK) {
            return status;
        }
        status = V3dTestCreateMapping(run, &buffer, V3D_SESSION_EXTRA_BUFFER_BYTES, name, &mapping, &address);
        if (status != OS_EOK) {
            return status;
        }
    }
    status = __CreateTarget(run, &many->Target);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: create-buffers: ok, %u extra buffers of %u bytes, then the target and the list",
           run->Result.Prefix, many->BufferCount - 2U, V3D_SESSION_EXTRA_BUFFER_BYTES);
    status = __MapTarget(run, &many->Target);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("%s: map-buffers: ok, %u buffers mapped, one more than a job may name", run->Result.Prefix,
           many->BufferCount);
    return OS_EOK;
}

static oserr_t
__ManySteps(
    _InOut_ struct V3dSessionMany* many)
{
    struct V3dTestRun* run = &many->Run;
    oserr_t            status;

    status = __OpenAndVersion(run, &many->Version);
    if (status != OS_EOK) {
        return status;
    }
    status = __LimitsStep(many);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestCreateContext(run);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateManyBuffers(many);
    if (status != OS_EOK) {
        return status;
    }
    return __ClearOneTarget(run, many->Version, &many->Target);
}

void
V3dSessionManyRun(
    _Out_ struct V3dSessionMany*         many,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs)
{
    memset(many, 0, sizeof(*many));
    V3dTestRunInit(&many->Run, V3D_SESSION_MANY_PREFIX, transport, waitNs);
    many->Run.Form = V3dTestJobFormSession;
    __TargetInit(&many->Target, "", V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE);

    if (__ManySteps(many) == OS_EOK) {
        many->Run.Result.Verdict = V3dTestPassed;
    }
    V3dTestReleaseAll(&many->Run);
}
