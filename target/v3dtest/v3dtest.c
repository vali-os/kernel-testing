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
 * V3D board test. A test program, never part of the normal system: it is
 * built by testing/sdtransfer_image.py (--program v3dtest) or
 * testing/v3dtest_boot.py and only goes into their test images. It runs eleven
 * tests against the V3D driver, one after the other, and logs a verdict for
 * each and one for the whole program. See README.md next to this file for
 * the output lines.
 * 1. The clear test (clear.c): a hand written render list clears a target.
 * 2. The triangle test (triangle.c): a job that Mesa made draws a triangle.
 * 3. The reset test (reset.c): a job hangs on purpose, the driver resets the
 *    GPU, and the clear job then runs on the same buffers.
 * 4. The triangle test again, with the prefix "v3d-triangle-after-reset",
 *    which shows that binning and the shaders work after a reset.
 * 5. The view cache test (view_cache.c): whether the client views of a
 *    buffer are cached or uncached.
 * 6. The handover test (stale.c): new buffers must read zero, also after
 *    the CPU cache evicted what it held for their pages.
 * 7. The GPU write test (stale.c): the clear colour the GPU wrote must
 *    survive the same evictions.
 * 8. The session clear test (session.c): the clear job sent as a session
 *    job, which names no buffers.
 * 9. The session triangle test (triangle.c): the triangle job sent as a
 *    session job.
 * 10. The write-while-busy test (session.c): the CPU writes the lists of a
 *     second job while session jobs run, and sends it without waiting.
 * 11. The many-buffers test (session.c): a session job in a session with
 *     more mapped buffers than a job may name.
 * Tests 8 to 11 need feature bit 9 of describe_gpu, which the driver sets
 * where every CPU view of its buffers is uncached (session.h).
 *
 * It runs as a system service: processd starts every service in the initial
 * ramdisk. Its log lines go to the system log, which syslogd prints on the
 * serial console.
 *
 * How it finds the driver, the way netd and syslogd find theirs:
 * 1. Wait for deviced, then subscribe to its device events.
 * 2. Ask deviced for every device of the graphics protocol. deviced answers
 *    with one protocol_device event for each device it knows now, and sends
 *    the same event to its subscribers when a driver announces the protocol
 *    later. The V3D module announces it once the GPU serves.
 * 3. The event carries the IPC handle of the driver. Every graphics call is
 *    sent there, on the process's own Gracht client.
 * The protocol ID is the low byte of the graphics contract's service ID,
 * which is the ID the V3D module announces. Every test uses the driver found
 * once. When none is found, every test fails at the find-device step.
 */

#include <ddk/service.h>
#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <errno.h>
#include <string.h>

#include <sys_device_service_client.h>

#include "clear.h"
#include "reset.h"
#include "session.h"
#include "stale.h"
#include "triangle.h"
#include "view_cache.h"

// The protocol ID the V3D module announces for the graphics protocol.
#define __GRAPHICS_PROTOCOL_ID ((uint8_t)(SERVICE_CTT_GRAPHICS_ID & 0xFF))

// How long the program waits for deviced, and then for the graphics device.
// The V3D module announces the device once the GPU serves, which on a board
// is a moment after deviced loaded the module during boot.
#define __DEVICED_WAIT_MS        10000U
#define __DEVICE_WAIT_SECONDS    10U

// How long the program waits for each job. A clear of one tile or the
// triangle takes far less on the GPU. The driver's hang check resets a GPU
// that does not move for a second, so a job has ended either way within this
// time.
#define __JOB_WAIT_NS (UINT64_C(3) * 1000000000U)

// How long the reset test waits for its hung job. Worked out from the
// hardware library (modules/graphics/v3d/hardware/reset.c, backend.c) for a
// reset that works on its first attempt:
// - The hang check looks every 500 ms, on the 10 ms timer step, and needs
//   two equal looks in a row: up to 2 * 500 ms plus three timer periods,
//   about 1030 ms from the submit.
// - On V3D 7.1 the sms block must isolate the GPU first, with a deadline of
//   100 ms, checked on the timer step: up to about 110 ms.
// - The power cycle runs on the next timer step, up to 10 ms later, and is
//   one DeviceReset to deviced. deviced's pm owner does not sleep there, it
//   only reads registers a bounded number of times, so this is the time of
//   one request to deviced.
// - The job ends right after the power cycle, and the wait answers in the
//   same worker step.
// So the job ends about 1.15 s after the submit on V3D 7.1 and about 1.04 s
// on V3D 4.2, plus the time of the request to deviced. 5 s leaves more than
// 3.5 s for that request and for a worker that is late.
#define __HANG_WAIT_NS (UINT64_C(5) * 1000000000U)

// Longest summary line, and the longest last line of the program. The last
// line with every test named is 187 bytes, within the 255 bytes Vali's
// system log keeps of a message (OSKERNELLOG_MESSAGE_MAX).
#define __SUMMARY_BYTES (V3D_TEST_REASON_BYTES + 64U)
#define __VERDICT_BYTES 256U

static_assert(sizeof(struct vali_link_message) <= sizeof(union V3dTestMessage),
              "union V3dTestMessage has no room for a Vali link message");

/** Where the search for the driver stands. */
enum __SearchState {
    __SearchWaiting,
    __SearchFound
};

/**
 * The driver search, shared between the test job and the event handler,
 * which runs on the job of the Gracht server.
 * Lock, Changed: Guard the fields and signal a found device.
 * State: Whether a device was found.
 * DeviceId, DriverId: The device and the IPC handle of its driver.
 */
static struct {
    struct usched_mtx  Lock;
    struct usched_cnd  Changed;
    enum __SearchState State;
    uuid_t             DeviceId;
    uuid_t             DriverId;
} g_search;

/** The tests of the program, in the order they run. */
enum __Test {
    __TestClear,
    __TestTriangle,
    __TestReset,
    __TestTriangleAfterReset,
    __TestViewCache,
    __TestStaleHandover,
    __TestStaleGpuWrite,
    __TestSessionClear,
    __TestSessionTriangle,
    __TestSessionWriteWhileBusy,
    __TestSessionManyBuffers,
    __TestCount
};

/**
 * The name of each test in the program's last line, and the prefix of its
 * lines.
 */
static const struct {
    const char* Name;
    const char* Prefix;
} g_tests[__TestCount] = {
    [__TestClear]                 = { "clear",                    "v3d-clear" },
    [__TestTriangle]              = { "triangle",                 "v3d-triangle" },
    [__TestReset]                 = { "reset",                    "v3d-reset" },
    [__TestTriangleAfterReset]    = { "triangle-after-reset",     "v3d-triangle-after-reset" },
    [__TestViewCache]             = { "view-cache",               "v3d-view-cache" },
    [__TestStaleHandover]         = { "stale-handover",           "v3d-stale-handover" },
    [__TestStaleGpuWrite]         = { "stale-gpu-write",          "v3d-stale-gpu-write" },
    [__TestSessionClear]          = { "session-clear",            "v3d-session-clear" },
    [__TestSessionTriangle]       = { "session-triangle",         "v3d-session-triangle" },
    [__TestSessionWriteWhileBusy] = { "session-write-while-busy", "v3d-session-write-while-busy" },
    [__TestSessionManyBuffers]    = { "session-many-buffers",     "v3d-session-many-buffers" }
};

// The runs of the tests. The clear and the reset test keep whole list
// buffer images, so the runs live here and not on the stack of the test job.
static struct V3dClear         g_clear;
static struct V3dTriangle      g_triangle;
static struct V3dReset         g_reset;
static struct V3dTriangle      g_triangleAfterReset;
static struct V3dViewCache     g_viewCache;
static struct V3dStaleHandover g_staleHandover;
static struct V3dStaleGpuWrite g_staleGpuWrite;
static struct V3dSessionClear  g_sessionClear;
static struct V3dTriangle      g_sessionTriangle;
static struct V3dSessionBusy   g_sessionBusy;
static struct V3dSessionMany   g_sessionMany;

static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint8_t    protocolId)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    if (protocolId != __GRAPHICS_PROTOCOL_ID) {
        return;
    }

    // The program uses the first graphics device. Both the answer to the
    // question and the broadcast can report the same device.
    usched_mtx_lock(&g_search.Lock);
    if (g_search.State == __SearchWaiting) {
        g_search.DeviceId = deviceId;
        g_search.DriverId = driverId;
        g_search.State = __SearchFound;
        usched_cnd_notify_all(&g_search.Changed);
    }
    usched_mtx_unlock(&g_search.Lock);
}

// The device events: the program waits for the first graphics device.
static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice
};

/////////////////////////////////////////////////////////////////////////////
// The transport on Vali: the process client, with every call addressed to
// the driver's IPC handle.

static void
__ValiPrepare(
    _In_  void*                 context,
    _Out_ union V3dTestMessage* message)
{
    uuid_t*                  driver = context;
    struct vali_link_message link = VALI_MSG_INIT_HANDLE(*driver);

    memcpy(message->Bytes, &link, sizeof(link));
}

static oserr_t
__ValiAwait(
    _In_ void*                          context,
    _In_ struct gracht_message_context* message)
{
    _CRT_UNUSED(context);

    // The asynchronous wait lets the Gracht server job receive the reply on
    // the process client while this job waits.
    if (gracht_client_await(GetGrachtClient(), message, GRACHT_AWAIT_ASYNC) != 0) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static uint64_t
__ValiNow(
    _In_ void* context)
{
    OSTimestamp_t now;
    _CRT_UNUSED(context);

    // A failed read gives a deadline of 0 plus the wait, which has passed:
    // the driver then answers the wait at once with a timeout.
    if (OSGetTime(OSTimeSource_MONOTONIC, &now) != OS_EOK) {
        ERROR("v3d-test: reading the monotonic clock failed");
        return 0;
    }
    return (uint64_t)now.Seconds * 1000000000U + (uint64_t)now.Nanoseconds;
}

/////////////////////////////////////////////////////////////////////////////
// Finding the driver.

static oserr_t
__Subscribe(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    int                      result;

    result = sys_device_subscribe(GetGrachtClient(), &context.base);
    if (result != 0) {
        ERROR("v3d-test: subscribing to deviced's events failed: %i", result);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static void
__Unsubscribe(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    int                      result;

    result = sys_device_unsubscribe(GetGrachtClient(), &context.base);
    if (result != 0) {
        WARNING("v3d-test: unsubscribing from deviced's events failed: %i", result);
    }
}

static oserr_t
__AskForGraphicsDevices(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    int                      result;

    result = sys_device_get_devices_by_protocol(GetGrachtClient(), &context.base, __GRAPHICS_PROTOCOL_ID);
    if (result != 0) {
        ERROR("v3d-test: asking deviced for graphics devices failed: %i", result);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief Waits until the event handler found a device, or the time is up.
 * @return OS_EOK with the driver's handle, OS_ETIMEOUT, or OS_EUNKNOWN when
 *         the clock or the wait failed.
 */
static oserr_t
__WaitForDevice(
    _Out_ uuid_t* deviceIdOut,
    _Out_ uuid_t* driverIdOut)
{
    struct timespec until;
    oserr_t         status = OS_EOK;

    if (usched_deadline_after_us((uint64_t)__DEVICE_WAIT_SECONDS * 1000000U, &until) != 0) {
        ERROR("v3d-test: reading the clock for the device wait failed: errno %i", errno);
        return OS_EUNKNOWN;
    }

    usched_mtx_lock(&g_search.Lock);
    while (g_search.State == __SearchWaiting) {
        if (usched_cnd_timedwait(&g_search.Changed, &g_search.Lock, &until) != 0) {
            if (errno == ETIME) {
                status = OS_ETIMEOUT;
            } else {
                ERROR("v3d-test: waiting for the graphics device failed: errno %i", errno);
                status = OS_EUNKNOWN;
            }
            break;
        }
    }
    if (g_search.State == __SearchFound) {
        *deviceIdOut = g_search.DeviceId;
        *driverIdOut = g_search.DriverId;
        status = OS_EOK;
    }
    usched_mtx_unlock(&g_search.Lock);
    return status;
}

/**
 * @brief Finds the graphics driver through deviced. Records a failure of
 * the find-device step in result when no device appears.
 * @return OS_EOK with the driver's handle, or an error.
 */
static oserr_t
__FindDriver(
    _InOut_ struct V3dTestResult* result,
    _Out_   uuid_t*               driverIdOut)
{
    uuid_t  deviceId;
    oserr_t status;

    status = OSServiceWaitForDevice(__DEVICED_WAIT_MS);
    if (status != OS_EOK) {
        V3dTestFail(result, V3dTestStepFindDevice, status, "deviced did not appear within %u ms", __DEVICED_WAIT_MS);
        return status;
    }

    // Subscribe first, so a driver that announces the protocol between the
    // two messages is still reported.
    status = __Subscribe();
    if (status != OS_EOK) {
        V3dTestFail(result, V3dTestStepFindDevice, status, "subscribing to deviced failed");
        return status;
    }
    status = __AskForGraphicsDevices();
    if (status != OS_EOK) {
        V3dTestFail(result, V3dTestStepFindDevice, status, "asking deviced for devices failed");
        __Unsubscribe();
        return status;
    }

    status = __WaitForDevice(&deviceId, driverIdOut);
    __Unsubscribe();
    if (status == OS_ETIMEOUT) {
        V3dTestFail(result, V3dTestStepFindDevice, status, "no graphics device appeared within %u s",
                    __DEVICE_WAIT_SECONDS);
        return status;
    }
    if (status != OS_EOK) {
        V3dTestFail(result, V3dTestStepFindDevice, status, "waiting for the device failed");
        return status;
    }
    NOTICE("v3d-test: find-device: ok, device %u, driver %u", deviceId, *driverIdOut);
    return OS_EOK;
}

/** Writes the summary line of one test: NOTICE for a pass, ERROR otherwise. */
static void
__LogSummary(
    _In_ const struct V3dTestResult* result)
{
    char summary[__SUMMARY_BYTES];

    V3dTestSummary(result, summary, sizeof(summary));
    if (result->Verdict == V3dTestPassed) {
        NOTICE("%s", summary);
    } else {
        ERROR("%s", summary);
    }
}

/** The result of a test. */
static struct V3dTestResult*
__ResultOf(
    _In_ enum __Test test)
{
    switch (test) {
        case __TestClear:                 return &g_clear.Run.Result;
        case __TestTriangle:              return &g_triangle.Run.Result;
        case __TestReset:                 return &g_reset.Clear.Run.Result;
        case __TestTriangleAfterReset:    return &g_triangleAfterReset.Run.Result;
        case __TestViewCache:             return &g_viewCache.Run.Result;
        case __TestStaleHandover:         return &g_staleHandover.Run.Result;
        case __TestStaleGpuWrite:         return &g_staleGpuWrite.Clear.Run.Result;
        case __TestSessionClear:          return &g_sessionClear.Run.Result;
        case __TestSessionTriangle:       return &g_sessionTriangle.Run.Result;
        case __TestSessionWriteWhileBusy: return &g_sessionBusy.Run.Result;
        case __TestSessionManyBuffers:    return &g_sessionMany.Run.Result;
        case __TestCount:                 break;
    }
    return NULL;
}

/** Runs one test on the driver. Its result is in its run afterwards. */
static void
__RunTest(
    _In_ enum __Test                    test,
    _In_ const struct V3dTestTransport* transport)
{
    switch (test) {
        case __TestClear:
            V3dClearRun(&g_clear, transport, __JOB_WAIT_NS, V3D_CLEAR_TIMED_JOBS);
            break;
        case __TestTriangle:
            V3dTriangleRun(&g_triangle, g_tests[test].Prefix, V3dTestJobFormList, transport, __JOB_WAIT_NS);
            break;
        case __TestReset:
            V3dResetRun(&g_reset, transport, __JOB_WAIT_NS, __HANG_WAIT_NS);
            break;
        case __TestTriangleAfterReset:
            V3dTriangleRun(&g_triangleAfterReset, g_tests[test].Prefix, V3dTestJobFormList, transport,
                           __JOB_WAIT_NS);
            break;
        case __TestViewCache:
            V3dViewCacheRun(&g_viewCache, transport, __JOB_WAIT_NS);
            break;
        case __TestStaleHandover:
            V3dStaleHandoverRun(&g_staleHandover, transport, __JOB_WAIT_NS);
            break;
        case __TestStaleGpuWrite:
            V3dStaleGpuWriteRun(&g_staleGpuWrite, transport, __JOB_WAIT_NS);
            break;
        case __TestSessionClear:
            V3dSessionClearRun(&g_sessionClear, transport, __JOB_WAIT_NS);
            break;
        case __TestSessionTriangle:
            V3dTriangleRun(&g_sessionTriangle, g_tests[test].Prefix, V3dTestJobFormSession, transport,
                           __JOB_WAIT_NS);
            break;
        case __TestSessionWriteWhileBusy:
            V3dSessionBusyRun(&g_sessionBusy, transport, __JOB_WAIT_NS);
            break;
        case __TestSessionManyBuffers:
            V3dSessionManyRun(&g_sessionMany, transport, __JOB_WAIT_NS);
            break;
        case __TestCount:
            break;
    }
}

/**
 * @brief Writes the last line of the program, which names every test that
 * did not pass. A test that never ran has no verdict and counts as failed.
 */
static void
__LogVerdict(void)
{
    const struct V3dTestResult* results[__TestCount];
    const char*                 names[__TestCount];
    char                        line[__VERDICT_BYTES];
    uint32_t                    i;

    for (i = 0; i < __TestCount; i++) {
        results[i] = __ResultOf((enum __Test)i);
        names[i] = g_tests[i].Name;
    }
    if (V3dTestVerdictLine(results, names, __TestCount, line, sizeof(line)) == V3dTestPassed) {
        NOTICE("%s", line);
    } else {
        ERROR("%s", line);
    }
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct V3dTestTransport transport = { 0 };
    struct V3dTestResult    found;
    uuid_t                  driverId = 0;
    uint32_t                i;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("v3d-test: started, looking for the graphics device for up to %u s", __DEVICE_WAIT_SECONDS);
    V3dTestResultInit(&found, "v3d-test");
    if (__FindDriver(&found, &driverId) == OS_EOK) {
        transport.Client = GetGrachtClient();
        transport.Context = &driverId;
        transport.Prepare = __ValiPrepare;
        transport.Await = __ValiAwait;
        transport.Now = __ValiNow;
    }

    // The tests run one after the other, each in a session of its own, and
    // each ends with its summary line. Without a driver each one gets the
    // failure of the search, under its own prefix.
    for (i = 0; i < __TestCount; i++) {
        struct V3dTestResult* result = __ResultOf((enum __Test)i);

        if (found.Verdict == V3dTestFailed) {
            *result = found;
            result->Prefix = g_tests[i].Prefix;
        } else {
            __RunTest((enum __Test)i, &transport);
        }
        __LogSummary(result);
    }

    // The verdict is the last line, so a person or a script can stop at it.
    __LogVerdict();
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    int result;
    _CRT_UNUSED(startupOptions);

    usched_mtx_init(&g_search.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_search.Changed);
    g_search.State = __SearchWaiting;

    // The device events arrive on the process client.
    result = sys_device_client_register(GetGrachtClient(), &g_deviceEvents);
    if (result != 0) {
        ERROR("v3d-test: registering the device events failed: %i", errno);
        __LogVerdict();
        return;
    }

    // ServiceInitialize must return quickly, so the tests run in their own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("v3d-test: the test job could not be queued");
        __LogVerdict();
    }
}
