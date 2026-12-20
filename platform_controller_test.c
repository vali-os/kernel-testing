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
 * Host test of the shared controller host (modules/platform/common/controller-host.c).
 * Exercises setup and teardown ordering, ServiceLock discipline, protocol
 * deduplication and limits, partial rollback, resumable teardown failures,
 * ReleaseAll continuing past busy devices, and driver protocol registration.
 */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <controller-host.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/usched/mutex.h>

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define DEV_A       10U
#define DEV_B       11U
#define DEV_C       12U
#define DEV_UNKNOWN 99U
#define KIND_TEST   0x05U
#define MAX_EVENTS  128U
#define MAX_MUTEXES 8U

enum EventKind {
    EvDescribe,
    EvPrepare,
    EvSelectRanges,
    EvAcquire0,
    EvAcquire1,
    EvPostAcquire,
    EvProtocol,
    EvEnable,
    EvOnStarted,
    EvDisable,
    EvRestore,
    EvRelease0,
    EvRelease1,
    EvStop
};

struct TestState {
    uint32_t Marker;
    uint32_t RestoreCalls;
};

static enum EventKind g_events[MAX_EVENTS];
static uint32_t       g_eventCount;
static char           g_log[1 << 15];
static size_t         g_logLength;

static PlatformControllerHost_t g_host;

static struct {
    struct usched_mtx* Mutex;
    bool               Held;
} g_mutexes[MAX_MUTEXES];
static uint32_t g_mutexCount;

static gracht_server_t* const g_server = (gracht_server_t*)0x5678;
static gracht_protocol_t      g_driverProtocol = { .id = 1 };
static gracht_protocol_t      g_proto1 = { .id = 10 };
static gracht_protocol_t      g_proto2 = { .id = 11 };
static gracht_protocol_t      g_proto3 = { .id = 12 };
static gracht_protocol_t      g_proto4 = { .id = 13 };
static gracht_protocol_t      g_proto5 = { .id = 14 };

static oserr_t  g_describeResult;
static oserr_t  g_prepareResult;
static oserr_t  g_selectResult;
static uint32_t g_selectCount;
static oserr_t  g_acquireResult[PLATFORM_CONTROLLER_MAX_RANGES];
static int      g_protocolResult;
static uint32_t g_protocolCalls;
static oserr_t  g_enableResult;
static oserr_t  g_disableResult;
static oserr_t  g_disableResultById[32];
static oserr_t  g_restoreResult;
static oserr_t  g_releaseResult[PLATFORM_CONTROLLER_MAX_RANGES];
static oserr_t  g_stopResult;
static bool     g_serveCheckDuringEnable;
static bool     g_serveDuringEnableOk;
static bool     g_failAcquireOnce;
static bool     g_failRestoreOnce;
static bool     g_failReleaseOnce;
static bool     g_failStopOnce;
static uint32_t g_overrideKinds;
static gracht_protocol_t* g_overrideProtocol;
static bool     g_useOverrides;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    int     written;

    (void)level;
    va_start(arguments, format);
    written = vsnprintf(g_log + g_logLength, sizeof(g_log) - g_logLength, format, arguments);
    va_end(arguments);
    if (written > 0 && g_logLength + (size_t)written + 1 < sizeof(g_log)) {
        g_logLength += (size_t)written;
        g_log[g_logLength++] = '\n';
        g_log[g_logLength] = '\0';
    }
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_log, text) != NULL;
}

static bool*
__MutexHeld(
    _In_ struct usched_mtx* mutex)
{
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Mutex == mutex) {
            return &g_mutexes[i].Held;
        }
    }
    return NULL;
}

static bool
__ServiceLockHeld(void)
{
    bool* held = __MutexHeld(&g_host.ServiceLock);

    return held != NULL && *held;
}

static void
__Record(
    _In_ enum EventKind kind)
{
    CHECK(!__ServiceLockHeld());
    CHECK(g_eventCount < MAX_EVENTS);
    g_events[g_eventCount++] = kind;
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    CHECK(type == USCHED_MUTEX_PLAIN);
    if (__MutexHeld(mutex) != NULL) {
        return;
    }
    CHECK(g_mutexCount < MAX_MUTEXES);
    g_mutexes[g_mutexCount].Mutex = mutex;
    g_mutexes[g_mutexCount].Held = false;
    g_mutexCount++;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    bool* held = __MutexHeld(mutex);

    CHECK(held != NULL && !*held);
    *held = true;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    bool* held = __MutexHeld(mutex);

    CHECK(held != NULL && *held);
    *held = false;
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

gracht_server_t*
__crt_get_module_server(void)
{
    return g_server;
}

int
gracht_server_register_protocol(
    gracht_server_t*   server,
    gracht_protocol_t* protocol)
{
    CHECK(server == g_server);
    CHECK(!__ServiceLockHeld());
    g_protocolCalls++;
    if (protocol != &g_driverProtocol) {
        __Record(EvProtocol);
    }
    return g_protocolResult;
}

oserr_t
DeviceSetStage(
    _In_ uuid_t           deviceId,
    _In_ enum DeviceStage stage)
{
    (void)deviceId;
    if (stage == DevicePrepare) {
        __Record(EvPrepare);
        return g_prepareResult;
    }
    if (stage == DeviceStop) {
        __Record(EvStop);
        if (g_failStopOnce) {
            g_failStopOnce = false;
            return OS_EDEVFAULT;
        }
        return g_stopResult;
    }
    CHECK(false);
    return OS_EINVALPARAMS;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* ioSpace)
{
    uint32_t index = ioSpace->Id;

    CHECK(index < PLATFORM_CONTROLLER_MAX_RANGES);
    __Record(index == 0 ? EvAcquire0 : EvAcquire1);
    if (index == 1 && g_failAcquireOnce) {
        g_failAcquireOnce = false;
        return OS_EDEVFAULT;
    }
    return g_acquireResult[index];
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* ioSpace)
{
    uint32_t index = ioSpace->Id;

    CHECK(index < PLATFORM_CONTROLLER_MAX_RANGES);
    __Record(index == 0 ? EvRelease0 : EvRelease1);
    if (index == 1 && g_failReleaseOnce) {
        g_failReleaseOnce = false;
        return OS_EDEVFAULT;
    }
    return g_releaseResult[index];
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   deviceId,
    _In_ uint32_t kinds)
{
    (void)kinds;
    __Record(EvEnable);
    if (g_serveCheckDuringEnable) {
        PlatformControllerDevice_t* device = PlatformControllerLockServing(&g_host, deviceId);

        g_serveDuringEnableOk = (device != NULL);
        PlatformControllerUnlock(&g_host);
    }
    return g_enableResult;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   deviceId,
    _In_ uint32_t kinds)
{
    (void)kinds;
    __Record(EvDisable);
    if (deviceId < 32 && g_disableResultById[deviceId] != OS_EOK) {
        return g_disableResultById[deviceId];
    }
    return g_disableResult;
}

static oserr_t
__HookDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ void*                       context)
{
    struct TestState* state = device->State;

    __Record(EvDescribe);
    if (state != NULL && context != NULL) {
        state->Marker = *(const uint32_t*)context;
    }
    if (g_useOverrides) {
        device->ControllerKinds = g_overrideKinds;
        device->ProtocolCount = 0;
        CHECK(PlatformControllerDeviceAddProtocol(device, g_overrideProtocol) == OS_EOK);
    }
    return g_describeResult;
}

static oserr_t
__HookSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    __Record(EvSelectRanges);
    if (g_selectResult != OS_EOK) {
        return g_selectResult;
    }
    device->RangeCount = g_selectCount;
    for (uint32_t i = 0; i < g_selectCount && i < PLATFORM_CONTROLLER_MAX_RANGES; i++) {
        memset(&device->Ranges[i], 0, sizeof(device->Ranges[i]));
        device->Ranges[i].Id = i;
    }
    return OS_EOK;
}

static void
__HookPostAcquire(
    _In_ PlatformControllerDevice_t* device)
{
    (void)device;
    __Record(EvPostAcquire);
}

static oserr_t
__HookRestore(
    _In_ PlatformControllerDevice_t* device)
{
    struct TestState* state = device->State;

    __Record(EvRestore);
    if (state != NULL) {
        state->RestoreCalls++;
    }
    if (g_failRestoreOnce) {
        g_failRestoreOnce = false;
        return OS_EDEVFAULT;
    }
    return g_restoreResult;
}

static void
__HookOnStarted(
    _In_ PlatformControllerDevice_t* device)
{
    (void)device;
    __Record(EvOnStarted);
}

static const PlatformControllerOperations_t g_ops = {
    .Describe = __HookDescribe,
    .SelectRanges = __HookSelectRanges,
    .PostAcquire = __HookPostAcquire,
    .Restore = __HookRestore,
    .OnStarted = __HookOnStarted
};

static void
__ResetHost(
    _In_ size_t             stateSize,
    _In_ uint32_t           defaultKinds,
    _In_ gracht_protocol_t* defaultProtocol)
{
    CHECK(g_host.Devices.head == NULL);
    g_eventCount = 0;
    g_logLength = 0;
    g_log[0] = '\0';
    g_describeResult = OS_EOK;
    g_prepareResult = OS_EOK;
    g_selectResult = OS_EOK;
    g_selectCount = 2;
    memset(g_acquireResult, 0, sizeof(g_acquireResult));
    g_protocolResult = 0;
    g_protocolCalls = 0;
    g_enableResult = OS_EOK;
    g_disableResult = OS_EOK;
    memset(g_disableResultById, 0, sizeof(g_disableResultById));
    g_restoreResult = OS_EOK;
    memset(g_releaseResult, 0, sizeof(g_releaseResult));
    g_stopResult = OS_EOK;
    g_serveCheckDuringEnable = false;
    g_serveDuringEnableOk = false;
    g_failAcquireOnce = false;
    g_failRestoreOnce = false;
    g_failStopOnce = false;
    g_failReleaseOnce = false;
    g_useOverrides = false;
    g_overrideKinds = 0;
    g_overrideProtocol = NULL;

    PlatformControllerHostInitialize(
        &g_host,
        "TEST-CTRL",
        stateSize,
        defaultKinds,
        defaultProtocol,
        &g_ops);
}

static void
__ExpectEvents(
    _In_ const enum EventKind* expected,
    _In_ uint32_t              count)
{
    CHECK(g_eventCount == count);
    for (uint32_t i = 0; i < count; i++) {
        CHECK(g_events[i] == expected[i]);
    }
}

static void
TestSetupTeardownOrderAndServeDuringEnable(void)
{
    static const enum EventKind setupOrder[] = {
        EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
        EvPostAcquire, EvProtocol, EvEnable, EvOnStarted
    };
    static const enum EventKind teardownOrder[] = {
        EvDisable, EvRestore, EvRelease1, EvRelease0, EvStop
    };
    PlatformControllerDevice_t* device;
    uint32_t                    marker = 0x12345678U;

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_serveCheckDuringEnable = true;

    PlatformControllerRegister(&g_host, DEV_A, &marker);
    __ExpectEvents(setupOrder, sizeof(setupOrder) / sizeof(setupOrder[0]));
    CHECK(g_serveDuringEnableOk);

    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL);
    CHECK(device->State != NULL);
    CHECK(((struct TestState*)device->State)->Marker == marker);
    PlatformControllerUnlock(&g_host);

    // Duplicate registration does nothing and leaves the first device intact.
    g_eventCount = 0;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_eventCount == 0);
    CHECK(__Logged("already registered"));

    // Register a second device with the same protocol: registered only once.
    g_eventCount = 0;
    g_serveCheckDuringEnable = false;
    PlatformControllerRegister(&g_host, DEV_B, NULL);
    CHECK(g_protocolCalls == 1);

    // Full teardown order for DEV_A.
    g_eventCount = 0;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EOK);
    __ExpectEvents(teardownOrder, sizeof(teardownOrder) / sizeof(teardownOrder[0]));
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_ENOENT);

    // Release DEV_B and check unknown lookup still takes and releases lock.
    CHECK(PlatformControllerUnregister(&g_host, DEV_B) == OS_EOK);
    CHECK(PlatformControllerLockServing(&g_host, DEV_UNKNOWN) == NULL);
    CHECK(__ServiceLockHeld());
    PlatformControllerUnlock(&g_host);
    CHECK(!__ServiceLockHeld());
    printf("setup/teardown order and serve during enable: passed\n");
}

static void
TestDisableBusyAndEnoent(void)
{
    PlatformControllerDevice_t* device;

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    PlatformControllerRegister(&g_host, DEV_A, NULL);

    // OS_EBUSY keeps the device serving and registered.
    g_eventCount = 0;
    g_disableResult = OS_EBUSY;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EBUSY);
    CHECK(g_eventCount == 1 && g_events[0] == EvDisable);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL);
    PlatformControllerUnlock(&g_host);

    // OS_ENOENT means deviced already removed the controller; teardown finishes.
    g_eventCount = 0;
    g_disableResult = OS_ENOENT;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EOK);
    CHECK(g_eventCount == 5);
    CHECK(g_events[0] == EvDisable);
    CHECK(g_events[4] == EvStop);
    printf("disable busy and enoent: passed\n");
}

static void
TestPartialSetupRollback(void)
{
    // Describe fails: only Restore runs, nothing prepared or acquired.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_describeResult = OS_EINVALPARAMS;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    CHECK(g_eventCount == 2 && g_events[0] == EvDescribe && g_events[1] == EvRestore);

    // Prepare fails: Restore runs, no Stop.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_prepareResult = OS_EUNKNOWN;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    CHECK(g_eventCount == 3 && g_events[2] == EvRestore);

    // RangeCount beyond maximum is rejected without acquiring any range.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_selectCount = PLATFORM_CONTROLLER_MAX_RANGES + 1U;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    CHECK(__Logged("maximum is"));

    // Second acquire fails: only range 0 is released, then Stop.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_failAcquireOnce = true;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvRestore, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }

    // Protocol registration fails: ranges released in reverse and Stop runs.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_protocolResult = -1;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvPostAcquire, EvProtocol, EvRestore, EvRelease1, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }

    // Enable fails: device stops serving, restores, releases in reverse, stops.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_enableResult = OS_EDEVFAULT;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvPostAcquire, EvProtocol, EvEnable, EvRestore, EvRelease1, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }
    printf("partial setup rollback: passed\n");
}

static void
TestResumableTeardownFailures(void)
{
    PlatformControllerDevice_t* device;

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    PlatformControllerRegister(&g_host, DEV_A, NULL);

    // 1. Restore fails: device stops serving and stays registered.
    g_eventCount = 0;
    g_failRestoreOnce = true;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EDEVFAULT);
    CHECK(g_eventCount == 2 && g_events[0] == EvDisable && g_events[1] == EvRestore);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device == NULL);
    PlatformControllerUnlock(&g_host);

    // 2. Retry: Disable is skipped, Restore succeeds, Release1 fails keeping RangesAcquired == 2.
    g_eventCount = 0;
    g_failReleaseOnce = true;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EDEVFAULT);
    CHECK(g_eventCount == 2 && g_events[0] == EvRestore && g_events[1] == EvRelease1);
    CHECK(((PlatformControllerDevice_t*)g_host.Devices.head->value)->RangesAcquired == 2);

    // 3. Retry: Release1 and Release0 succeed, Stop fails keeping StagePrepared.
    g_eventCount = 0;
    g_failStopOnce = true;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EDEVFAULT);
    CHECK(g_eventCount == 4 && g_events[0] == EvRestore && g_events[1] == EvRelease1 &&
          g_events[2] == EvRelease0 && g_events[3] == EvStop);
    CHECK(((PlatformControllerDevice_t*)g_host.Devices.head->value)->RangesAcquired == 0);

    // 4. Final retry finishes Stop and removes the device.
    g_eventCount = 0;
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EOK);
    CHECK(g_eventCount == 2 && g_events[0] == EvRestore && g_events[1] == EvStop);
    CHECK(g_host.Devices.head == NULL);
    printf("resumable teardown failures: passed\n");
}

static void
TestReleaseAllAndProtocolLimits(void)
{
    PlatformControllerDevice_t* device;

    __ResetHost(0, 0, NULL);
    // Register with StateSize 0 and ControllerKinds 0: no enable/disable calls.
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL && device->State == NULL);
    PlatformControllerUnlock(&g_host);
    CHECK(PlatformControllerUnregister(&g_host, DEV_A) == OS_EOK);
    for (uint32_t i = 0; i < g_eventCount; i++) {
        CHECK(g_events[i] != EvEnable && g_events[i] != EvDisable);
    }

    // ReleaseAll continues past a busy device.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    PlatformControllerRegister(&g_host, DEV_B, NULL);
    PlatformControllerRegister(&g_host, DEV_C, NULL);
    g_disableResultById[DEV_B] = OS_EBUSY;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head != NULL);
    CHECK(((PlatformControllerDevice_t*)g_host.Devices.head->value)->DeviceId == DEV_B);
    CHECK(g_host.Devices.head->next == NULL);
    g_disableResultById[DEV_B] = OS_EOK;
    CHECK(PlatformControllerUnregister(&g_host, DEV_B) == OS_EOK);

    // Protocol table limit rejects a fifth distinct protocol.
    __ResetHost(sizeof(struct TestState), KIND_TEST, NULL);
    g_useOverrides = true;
    g_overrideKinds = KIND_TEST;
    g_overrideProtocol = &g_proto1;
    PlatformControllerRegister(&g_host, DEV_A, NULL);
    g_overrideProtocol = &g_proto2;
    PlatformControllerRegister(&g_host, DEV_B, NULL);
    g_overrideProtocol = &g_proto3;
    PlatformControllerRegister(&g_host, DEV_C, NULL);
    g_overrideProtocol = &g_proto4;
    PlatformControllerRegister(&g_host, 13U, NULL);
    device = PlatformControllerLockServing(&g_host, 13U);
    CHECK(device != NULL);
    PlatformControllerUnlock(&g_host);
    g_overrideProtocol = &g_proto5;
    PlatformControllerRegister(&g_host, 14U, NULL);
    CHECK(__Logged("protocol table is full"));
    CHECK(PlatformControllerUnregister(&g_host, 14U) == OS_ENOENT);
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head == NULL);

    // RegisterDriverProtocol maps failure to OS_EUNKNOWN.
    g_protocolResult = 0;
    CHECK(PlatformControllerRegisterDriverProtocol("TEST-CTRL", &g_driverProtocol) == OS_EOK);
    g_protocolResult = -5;
    CHECK(PlatformControllerRegisterDriverProtocol("TEST-CTRL", &g_driverProtocol) == OS_EUNKNOWN);

    // Multi-protocol device registers each distinct protocol once.
    {
        PlatformControllerDevice_t fakeDevice;

        memset(&fakeDevice, 0, sizeof(fakeDevice));
        CHECK(PlatformControllerDeviceAddProtocol(&fakeDevice, &g_proto1) == OS_EOK);
        CHECK(PlatformControllerDeviceAddProtocol(&fakeDevice, &g_proto2) == OS_EOK);
        CHECK(PlatformControllerDeviceAddProtocol(&fakeDevice, &g_proto3) == OS_EOK);
        CHECK(PlatformControllerDeviceAddProtocol(&fakeDevice, &g_proto4) == OS_EOK);
        CHECK(PlatformControllerDeviceAddProtocol(&fakeDevice, &g_proto5) == OS_ENOTSUPPORTED);
        CHECK(fakeDevice.ProtocolCount == PLATFORM_CONTROLLER_MAX_PROTOCOLS);
    }
    printf("release all and protocol limits: passed\n");
}

int
main(void)
{
    TestSetupTeardownOrderAndServeDuringEnable();
    TestDisableBusyAndEnoent();
    TestPartialSetupRollback();
    TestResumableTeardownFailures();
    TestReleaseAllAndProtocolLimits();
    printf("platform controller host tests: passed\n");
    return 0;
}
