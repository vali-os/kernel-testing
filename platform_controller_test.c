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
 * Exercises the block table and its lookup, setup and teardown ordering,
 * the discipline of the list lock and the device locks, protocol
 * deduplication and limits, partial
 * rollback, the module stop (ReleaseAll) continuing past a device that does
 * not stop and resuming a rollback that did not finish, driver protocol
 * registration, and the four options a block type selects: DeviceStart with
 * DMA memory, enabling each controller kind on its own, a hook that refuses
 * a stop, and register ranges the device can serve without.
 */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ddk/platform/controller-host.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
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
#define MAX_MUTEXES 64U

// The Kind numbers of the test tables.
#define TYPE_FIRST  1U
#define TYPE_SECOND 2U

enum EventKind {
    EvNode,
    EvDescribe,
    EvPrepare,
    EvSelectRanges,
    EvAcquire0,
    EvAcquire1,
    EvOpenDma,
    EvStart,
    EvCheck,
    EvProtocol,
    EvEnable,
    EvOnStarted,
    EvCanStop,
    EvDisable,
    EvRestore,
    EvCloseDma,
    EvRelease0,
    EvRelease1,
    EvStop
};

struct TestState {
    uint32_t Marker;
    uint32_t RestoreCalls;
};

static enum EventKind g_events[MAX_EVENTS];
static uint32_t       g_eventValues[MAX_EVENTS];
static uint32_t       g_eventCount;
static char           g_log[1 << 15];
static size_t         g_logLength;

static PlatformControllerHost_t      g_host;
static PlatformControllerBlockType_t g_types[8];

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
static gracht_protocol_t      g_proto6 = { .id = 15 };
static gracht_protocol_t      g_proto7 = { .id = 16 };

// The contract tables of the test types, one set per type, indexed by the
// type's Kind. The host reads only which tables are set and their protocol.
#define MAX_TYPES 8U
static struct {
    PlatformGpioOperations_t        Gpio;
    PlatformClockOperations_t       Clock;
    PlatformPinsOperations_t        Pins;
    PlatformResetOperations_t       Reset;
    PlatformPowerDomainOperations_t PowerDomain;
    PlatformFirmwareOperations_t    Firmware;
} g_tables[MAX_TYPES];

static enum PlatformControllerIdentity g_identity;
static const char* g_compatible;
static uint32_t    g_compatibleLength;
static oserr_t     g_describeResult;
static oserr_t     g_prepareResult;
static oserr_t     g_startResult;
static oserr_t     g_selectResult;
static uint32_t    g_selectCount;
static oserr_t     g_acquireResult[PLATFORM_CONTROLLER_MAX_RANGES];
static oserr_t     g_openDmaResult;
static oserr_t     g_checkResult;
static uint32_t    g_checkKinds;
static int         g_protocolResult;
static uint32_t    g_protocolCalls;
static oserr_t     g_enableResult;
static oserr_t     g_enableResultByKind[32];
static oserr_t     g_disableResult;
static oserr_t     g_disableResultById[32];
static oserr_t     g_canStopResult;
static oserr_t     g_restoreResult;
static oserr_t     g_closeDmaResult;
static oserr_t     g_releaseResult[PLATFORM_CONTROLLER_MAX_RANGES];
static oserr_t     g_stopResult;
static bool        g_serveCheckDuringEnable;
static bool        g_serveDuringEnableOk;
static bool        g_failAcquireOnce;
static bool        g_failRestoreOnce;
static bool        g_failReleaseOnce;
static bool        g_failStopOnce;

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
__Held(
    _In_ struct usched_mtx* mutex)
{
    bool* held = __MutexHeld(mutex);

    return held != NULL && *held;
}

// Whether a lock of the requests is held: the list lock or the ServeLock of
// any device. The host's Lock does not count.
static bool
__RequestLockHeld(void)
{
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Held && g_mutexes[i].Mutex != &g_host.Lock) {
            return true;
        }
    }
    return false;
}

// Every call that reaches deviced or a driver hook runs without a lock of
// the requests. CanStop is the one hook that runs with one, its device's
// ServeLock, which __HookCanStop checks.
static void
__RecordValue(
    _In_ enum EventKind kind,
    _In_ uint32_t       value)
{
    CHECK(kind == EvCanStop || !__RequestLockHeld());
    CHECK(g_eventCount < MAX_EVENTS);
    g_eventValues[g_eventCount] = value;
    g_events[g_eventCount++] = kind;
}

static void
__Record(
    _In_ enum EventKind kind)
{
    __RecordValue(kind, 0);
}

static bool
__HasEvent(
    _In_ enum EventKind kind)
{
    for (uint32_t i = 0; i < g_eventCount; i++) {
        if (g_events[i] == kind) {
            return true;
        }
    }
    return false;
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

// The test runs on one thread, so no request holds a record while it is
// removed, and a wait for one would never end.
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; }
void
usched_cnd_wait(
    struct usched_cnd* condition,
    struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    CHECK(false);
}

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
    CHECK(!__RequestLockHeld());
    g_protocolCalls++;
    if (protocol != &g_driverProtocol) {
        __Record(EvProtocol);
    }
    return g_protocolResult;
}

// The lookup takes the identities of the description. No firmware node is
// read.
oserr_t
DeviceFirmwareNodeRead(
    _In_  uuid_t                device,
    _Out_ DeviceFirmwareNode_t* node)
{
    (void)device;
    (void)node;
    __Record(EvNode);
    CHECK(false);
    return OS_ENOTSUPPORTED;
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
    if (stage == DeviceStart) {
        __Record(EvStart);
        return g_startResult;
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
    __RecordValue(EvEnable, kinds);
    if (g_serveCheckDuringEnable) {
        PlatformControllerDevice_t* device = PlatformControllerLockServing(&g_host, deviceId);

        g_serveDuringEnableOk = (device != NULL);
        PlatformControllerUnlock(&g_host, device);
    }
    // A single kind has an answer of its own, a set of kinds the common one.
    for (uint32_t bit = 0; bit < 32; bit++) {
        if (kinds == (1U << bit)) {
            return g_enableResultByKind[bit];
        }
    }
    return g_enableResult;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   deviceId,
    _In_ uint32_t kinds)
{
    __RecordValue(EvDisable, kinds);
    if (deviceId < 32 && g_disableResultById[deviceId] != OS_EOK) {
        return g_disableResultById[deviceId];
    }
    return g_disableResult;
}

static oserr_t
__HookDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    struct TestState* state = device->State;

    __Record(EvDescribe);
    if (state != NULL && context != NULL) {
        state->Marker = *(const uint32_t*)context;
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

static oserr_t
__HookOpenDma(
    _In_ PlatformControllerDevice_t* device)
{
    (void)device;
    __Record(EvOpenDma);
    return g_openDmaResult;
}

static oserr_t
__HookCheck(
    _In_ PlatformControllerDevice_t* device)
{
    __Record(EvCheck);
    if (g_checkKinds != 0) {
        device->ControllerKinds = g_checkKinds;
    }
    return g_checkResult;
}

static void
__HookOnStarted(
    _In_ PlatformControllerDevice_t* device)
{
    (void)device;
    __Record(EvOnStarted);
}

static oserr_t
__HookCanStop(
    _In_ PlatformControllerDevice_t* device)
{
    // The hook reads the state requests of the device change: it runs with
    // that device's ServeLock, and with no other lock of the requests.
    CHECK(__Held(&device->ServeLock) && !__Held(&g_host.ListLock));
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        CHECK(!g_mutexes[i].Held || g_mutexes[i].Mutex == &device->ServeLock || g_mutexes[i].Mutex == &g_host.Lock);
    }
    __Record(EvCanStop);
    return g_canStopResult;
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

static oserr_t
__HookCloseDma(
    _In_ PlatformControllerDevice_t* device)
{
    (void)device;
    __Record(EvCloseDma);
    return g_closeDmaResult;
}

static const PlatformControllerOperations_t g_ops = {
    .Describe = __HookDescribe,
    .SelectRanges = __HookSelectRanges,
    .OpenDma = __HookOpenDma,
    .Check = __HookCheck,
    .OnStarted = __HookOnStarted,
    .Restore = __HookRestore,
    .CloseDma = __HookCloseDma
};

// A type with every default and the test hooks, but no CanStop. It gets one
// contract table, with protocol, for each kind of controllerKinds.
static PlatformControllerBlockType_t
__Type(
    _In_ uint32_t           kind,
    _In_ const char*        compatible,
    _In_ size_t             stateSize,
    _In_ uint32_t           controllerKinds,
    _In_ gracht_protocol_t* protocol)
{
    PlatformControllerBlockType_t type;

    CHECK(kind < MAX_TYPES);
    CHECK((controllerKinds & ~(DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_FIRMWARE |
                               DEVICE_CONTROLLER_PINS | DEVICE_CONTROLLER_RESET |
                               DEVICE_CONTROLLER_POWER_DOMAIN)) == 0);
    memset(&g_tables[kind], 0, sizeof(g_tables[kind]));
    memset(&type, 0, sizeof(type));
    type.Kind = kind;
    type.Compatible = compatible;
    type.StateSize = stateSize;
    type.Operations = g_ops;
    if (controllerKinds & DEVICE_CONTROLLER_GPIO) {
        g_tables[kind].Gpio.Protocol = protocol;
        type.Gpio = &g_tables[kind].Gpio;
    }
    if (controllerKinds & DEVICE_CONTROLLER_CLOCK) {
        g_tables[kind].Clock.Protocol = protocol;
        type.Clock = &g_tables[kind].Clock;
    }
    if (controllerKinds & DEVICE_CONTROLLER_FIRMWARE) {
        g_tables[kind].Firmware.Protocol = protocol;
        type.Firmware = &g_tables[kind].Firmware;
    }
    if (controllerKinds & DEVICE_CONTROLLER_PINS) {
        g_tables[kind].Pins.Protocol = protocol;
        type.Pins = &g_tables[kind].Pins;
    }
    if (controllerKinds & DEVICE_CONTROLLER_RESET) {
        g_tables[kind].Reset.Protocol = protocol;
        type.Reset = &g_tables[kind].Reset;
    }
    if (controllerKinds & DEVICE_CONTROLLER_POWER_DOMAIN) {
        g_tables[kind].PowerDomain.Protocol = protocol;
        type.PowerDomain = &g_tables[kind].PowerDomain;
    }
    return type;
}

// Registers a device with the identities of g_compatible, as the module does
// with the description deviced sends.
static void
__Register(
    _In_ uuid_t      deviceId,
    _In_ const void* context)
{
    PlatformControllerRegister(&g_host, deviceId, g_identity, g_compatible, g_compatibleLength, context);
}

static void
__ResetModel(void)
{
    CHECK(g_host.Devices.head == NULL);
    g_eventCount = 0;
    g_logLength = 0;
    g_log[0] = '\0';
    g_identity = PlatformControllerIdentityCompatible;
    g_compatible = "vendor,first";
    g_compatibleLength = sizeof("vendor,first");
    g_describeResult = OS_EOK;
    g_prepareResult = OS_EOK;
    g_startResult = OS_EOK;
    g_selectResult = OS_EOK;
    g_selectCount = 2;
    memset(g_acquireResult, 0, sizeof(g_acquireResult));
    g_openDmaResult = OS_EOK;
    g_checkResult = OS_EOK;
    g_checkKinds = 0;
    g_protocolResult = 0;
    g_protocolCalls = 0;
    g_enableResult = OS_EOK;
    memset(g_enableResultByKind, 0, sizeof(g_enableResultByKind));
    g_disableResult = OS_EOK;
    memset(g_disableResultById, 0, sizeof(g_disableResultById));
    g_canStopResult = OS_EOK;
    g_restoreResult = OS_EOK;
    g_closeDmaResult = OS_EOK;
    memset(g_releaseResult, 0, sizeof(g_releaseResult));
    g_stopResult = OS_EOK;
    g_serveCheckDuringEnable = false;
    g_serveDuringEnableOk = false;
    g_failAcquireOnce = false;
    g_failRestoreOnce = false;
    g_failStopOnce = false;
    g_failReleaseOnce = false;
}

// A host with one type, found by the compatible "vendor,first".
static void
__ResetHost(
    _In_ size_t             stateSize,
    _In_ uint32_t           controllerKinds,
    _In_ gracht_protocol_t* protocol)
{
    __ResetModel();
    g_types[0] = __Type(TYPE_FIRST, "vendor,first", stateSize, controllerKinds, protocol);
    PlatformControllerHostInitialize(&g_host, "TEST-CTRL", g_types, 1);
}

// A host with two types found by the compatible list of the description.
static void
__ResetTableHost(void)
{
    __ResetModel();
    g_types[0] = __Type(TYPE_FIRST, "vendor,first", sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[1] = __Type(TYPE_SECOND, "vendor,second", sizeof(struct TestState), KIND_TEST, &g_proto2);
    PlatformControllerHostInitialize(&g_host, "TEST-CTRL", g_types, 2);
}

static void
__ExpectEvents(
    _In_ const enum EventKind* expected,
    _In_ uint32_t              count)
{
    if (g_eventCount != count) {
        printf("%u events, expected %u\n", g_eventCount, count);
    }
    CHECK(g_eventCount == count);
    for (uint32_t i = 0; i < count; i++) {
        if (g_events[i] != expected[i]) {
            printf("event %u is %u, expected %u\n", i, g_events[i], expected[i]);
        }
        CHECK(g_events[i] == expected[i]);
    }
}

static PlatformControllerDevice_t*
__Listed(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_host.Devices, (void*)(uintptr_t)deviceId);
}

static void
TestSetupTeardownOrderAndServeDuringEnable(void)
{
    static const enum EventKind setupOrder[] = {
        EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
        EvCheck, EvProtocol, EvEnable, EvOnStarted
    };
    static const enum EventKind teardownOrder[] = {
        EvDisable, EvRestore, EvRelease1, EvRelease0, EvStop
    };
    PlatformControllerDevice_t* device;
    uint32_t                    marker = 0x12345678U;

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_serveCheckDuringEnable = true;

    __Register(DEV_A, &marker);
    __ExpectEvents(setupOrder, sizeof(setupOrder) / sizeof(setupOrder[0]));
    CHECK(g_serveDuringEnableOk);
    CHECK(g_eventValues[7] == KIND_TEST);

    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL);
    CHECK(device->State != NULL && device->Type == &g_types[0]);
    CHECK(((struct TestState*)device->State)->Marker == marker);
    CHECK(device->Stage == PlatformControllerStagePrepared);
    PlatformControllerUnlock(&g_host, device);

    // Duplicate registration does nothing and leaves the first device intact.
    g_eventCount = 0;
    __Register(DEV_A, NULL);
    CHECK(g_eventCount == 0);
    CHECK(__Logged("already registered"));

    // Register a second device with the same protocol: registered only once.
    g_eventCount = 0;
    g_serveCheckDuringEnable = false;
    __Register(DEV_B, NULL);
    CHECK(g_protocolCalls == 1);

    // The module stop tears both down, each in the full order.
    g_eventCount = 0;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 10);
    for (uint32_t i = 0; i < 5; i++) {
        CHECK(g_events[i] == teardownOrder[i] && g_events[5 + i] == teardownOrder[i]);
    }
    CHECK(g_host.Devices.head == NULL);
    CHECK(__Logged("TEST-CTRL 10: device released") && __Logged("TEST-CTRL 11: device released"));

    // An unknown device still takes and releases the lock.
    CHECK(PlatformControllerLockServing(&g_host, DEV_UNKNOWN) == NULL);
    CHECK(!__RequestLockHeld());
    PlatformControllerUnlock(&g_host, NULL);
    CHECK(!__RequestLockHeld());
    printf("setup/teardown order and serve during enable: passed\n");
}

// The table is searched with the identities of the description, and the
// first entry that names a type decides. An unknown device is refused before
// it is prepared. No firmware node is read.
static void
TestBlockTable(void)
{
    PlatformControllerDevice_t* device;

    __ResetTableHost();
    __Register(DEV_A, NULL);
    CHECK(g_events[0] == EvDescribe && g_events[1] == EvPrepare);
    device = __Listed(DEV_A);
    CHECK(device != NULL && device->Type == &g_types[0] && device->State != NULL);

    // The second entry of the list names the second type.
    g_compatible = "vendor,other\0vendor,second";
    g_compatibleLength = sizeof("vendor,other\0vendor,second");
    __Register(DEV_B, NULL);
    device = __Listed(DEV_B);
    CHECK(device != NULL && device->Type == &g_types[1]);

    // The first entry that names a type wins, also over a later one.
    g_compatible = "vendor,other\0vendor,second\0vendor,first";
    g_compatibleLength = sizeof("vendor,other\0vendor,second\0vendor,first");
    __Register(DEV_C, NULL);
    CHECK(__Listed(DEV_C) != NULL && __Listed(DEV_C)->Type == &g_types[1]);

    // The kinds of a device follow from the tables of its type.
    CHECK(__Listed(DEV_B)->ControllerKinds == KIND_TEST);
    PlatformControllerReleaseAll(&g_host);

    // A compatible no type names: nothing is listed, prepared or restored.
    __ResetTableHost();
    g_compatible = "vendor,third\0vendor,fourth";
    g_compatibleLength = sizeof("vendor,third\0vendor,fourth");
    __Register(DEV_A, NULL);
    CHECK(g_eventCount == 0 && g_host.Devices.head == NULL);
    CHECK(__Logged("TEST-CTRL 10: the device is no TEST-CTRL block this driver knows (first identity vendor,third)"));
    CHECK(__Logged("setup failed"));

    // A list cut short, without its last NUL byte, is refused, and so is an
    // empty one.
    __ResetTableHost();
    g_compatibleLength = sizeof("vendor,first") - 1;
    __Register(DEV_A, NULL);
    CHECK(g_eventCount == 0 && g_host.Devices.head == NULL && __Logged("no readable identity list"));
    __ResetTableHost();
    g_compatibleLength = 0;
    __Register(DEV_A, NULL);
    CHECK(g_eventCount == 0 && g_host.Devices.head == NULL && __Logged("no readable identity list"));
    __ResetTableHost();
    g_compatible = NULL;
    g_compatibleLength = 0;
    __Register(DEV_A, NULL);
    CHECK(g_eventCount == 0 && g_host.Devices.head == NULL);

    // A failed Describe: listed for its teardown only, nothing is prepared
    // or restored.
    __ResetTableHost();
    g_describeResult = OS_EINVALPARAMS;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    CHECK(g_eventCount == 1 && g_events[0] == EvDescribe);
    CHECK(__Logged("the description of the vendor,first block cannot be used"));

    // An ACPI description is matched with the AcpiId of the types, its _HID
    // first, then its _CIDs. The compatibles of the types do not count.
    __ResetTableHost();
    g_types[0].AcpiId = "TEST0001";
    g_types[1].AcpiId = "TEST0002";
    g_identity = PlatformControllerIdentityAcpi;
    g_compatible = "TEST0002\0TEST0001";
    g_compatibleLength = sizeof("TEST0002\0TEST0001");
    __Register(DEV_A, NULL);
    CHECK(__Listed(DEV_A) != NULL && __Listed(DEV_A)->Type == &g_types[1]);
    g_compatible = "PNP0C02\0TEST0001";
    g_compatibleLength = sizeof("PNP0C02\0TEST0001");
    __Register(DEV_B, NULL);
    CHECK(__Listed(DEV_B) != NULL && __Listed(DEV_B)->Type == &g_types[0]);
    g_compatible = "vendor,first";
    g_compatibleLength = sizeof("vendor,first");
    __Register(DEV_C, NULL);
    CHECK(__Listed(DEV_C) == NULL && __Logged("TEST-CTRL 12: the device is no TEST-CTRL block"));
    PlatformControllerReleaseAll(&g_host);
    CHECK(!__HasEvent(EvNode));
    printf("block table and lookup: passed\n");
}

static void
TestDisableBusyAndEnoent(void)
{
    PlatformControllerDevice_t* device;

    // OS_EBUSY at the module stop keeps the device serving and listed.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    __Register(DEV_A, NULL);
    g_eventCount = 0;
    g_disableResult = OS_EBUSY;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 1 && g_events[0] == EvDisable);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL);
    PlatformControllerUnlock(&g_host, device);
    CHECK(__Logged("keeping device serving") && __Logged("teardown did not finish"));

    // The test frees the device. A module stops only once.
    g_disableResult = OS_EOK;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head == NULL);

    // OS_ENOENT means deviced already removed the controller; teardown finishes.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    __Register(DEV_A, NULL);
    g_eventCount = 0;
    g_disableResult = OS_ENOENT;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 5);
    CHECK(g_events[0] == EvDisable);
    CHECK(g_events[4] == EvStop);
    CHECK(g_host.Devices.head == NULL);
    printf("disable busy and enoent: passed\n");
}

static void
TestPartialSetupRollback(void)
{
    // Prepare fails: Restore runs, no Stop.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_prepareResult = OS_EUNKNOWN;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    CHECK(g_eventCount == 3 && g_events[2] == EvRestore);

    // RangeCount beyond maximum is rejected without acquiring any range.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_selectCount = PLATFORM_CONTROLLER_MAX_RANGES + 1U;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    CHECK(__Logged("maximum is"));
    CHECK(!__HasEvent(EvAcquire0));

    // Second acquire fails: only range 0 is released, then Stop.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_failAcquireOnce = true;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvRestore, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }

    // Check fails: nothing is registered or served.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_checkResult = OS_EDEVFAULT;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvCheck, EvRestore, EvRelease1, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }

    // Protocol registration fails: ranges released in reverse and Stop runs.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_protocolResult = -1;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvCheck, EvProtocol, EvRestore, EvRelease1, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }

    // Enable fails: device stops serving, restores, releases in reverse, stops.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_enableResult = OS_EDEVFAULT;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL);
    {
        static const enum EventKind expected[] = {
            EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
            EvCheck, EvProtocol, EvEnable, EvRestore, EvRelease1, EvRelease0, EvStop
        };
        __ExpectEvents(expected, sizeof(expected) / sizeof(expected[0]));
    }
    CHECK(__Logged("enabling controller kinds 0x5 failed"));
    printf("partial setup rollback: passed\n");
}

// A rollback that does not finish keeps the device listed, without serving,
// and the module stop makes one more attempt, which goes on at the step that
// failed.
static void
TestRollbackResumedAtStop(void)
{
    PlatformControllerDevice_t* device;

    // Restore fails: nothing after it runs.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_enableResult = OS_EDEVFAULT;
    g_failRestoreOnce = true;
    __Register(DEV_A, NULL);
    device = __Listed(DEV_A);
    CHECK(device != NULL && device->RangesAcquired == 2 && device->Stage == PlatformControllerStagePrepared);
    CHECK(!__HasEvent(EvRelease1) && !__HasEvent(EvStop));
    CHECK(PlatformControllerLockServing(&g_host, DEV_A) == NULL && !__RequestLockHeld());

    // The stop: Disable is not repeated, Restore succeeds, Release1 fails and
    // the record still names both ranges.
    g_eventCount = 0;
    g_failReleaseOnce = true;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 2 && g_events[0] == EvRestore && g_events[1] == EvRelease1);
    CHECK(__Listed(DEV_A)->RangesAcquired == 2);

    // The test frees the device: both ranges and the stage.
    g_eventCount = 0;
    g_failStopOnce = true;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 4 && g_events[0] == EvRestore && g_events[1] == EvRelease1 &&
          g_events[2] == EvRelease0 && g_events[3] == EvStop);
    CHECK(__Listed(DEV_A)->RangesAcquired == 0 && __Listed(DEV_A)->Stage == PlatformControllerStagePrepared);
    g_eventCount = 0;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 2 && g_events[0] == EvRestore && g_events[1] == EvStop);
    CHECK(g_host.Devices.head == NULL);
    printf("rollback resumed at the module stop: passed\n");
}

static void
TestReleaseAllAndProtocolLimits(void)
{
    PlatformControllerDevice_t* device;
    gracht_protocol_t*          protocols[] = {
        &g_proto1, &g_proto2, &g_proto3, &g_proto4, &g_proto5, &g_proto6, &g_proto7
    };
    static const char* const    names[] = {
        "vendor,p0", "vendor,p1", "vendor,p2", "vendor,p3", "vendor,p4", "vendor,p5", "vendor,p6"
    };

    __ResetHost(0, 0, NULL);
    // Register with StateSize 0 and ControllerKinds 0: no enable/disable calls.
    __Register(DEV_A, NULL);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL && device->State == NULL);
    PlatformControllerUnlock(&g_host, device);
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head == NULL);
    for (uint32_t i = 0; i < g_eventCount; i++) {
        CHECK(g_events[i] != EvEnable && g_events[i] != EvDisable);
    }

    // ReleaseAll continues past a busy device.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    __Register(DEV_A, NULL);
    __Register(DEV_B, NULL);
    __Register(DEV_C, NULL);
    g_disableResultById[DEV_B] = OS_EBUSY;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head != NULL);
    CHECK(((PlatformControllerDevice_t*)g_host.Devices.head->value)->DeviceId == DEV_B);
    CHECK(g_host.Devices.head->next == NULL);
    g_disableResultById[DEV_B] = OS_EOK;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head == NULL);

    // Protocol table limit rejects a seventh distinct protocol.
    __ResetModel();
    for (uint32_t i = 0; i < 7; i++) {
        g_types[i] = __Type(i, names[i], sizeof(struct TestState), DEVICE_CONTROLLER_GPIO, protocols[i]);
    }
    PlatformControllerHostInitialize(&g_host, "TEST-CTRL", g_types, 7);
    for (uint32_t i = 0; i < 7; i++) {
        g_compatible = names[i];
        g_compatibleLength = (uint32_t)strlen(names[i]) + 1U;
        __Register(DEV_A + i, NULL);
        CHECK((__Listed(DEV_A + i) != NULL) == (i < 6));
    }
    CHECK(g_host.RegisteredProtocolCount == PLATFORM_CONTROLLER_MAX_PROTOCOLS);
    CHECK(__Logged("protocol table is full"));
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head == NULL);

    // A contract table without its protocol is refused before it serves.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_tables[TYPE_FIRST].Firmware.Protocol = NULL;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL && !__HasEvent(EvEnable));
    CHECK(__Logged("TEST-CTRL 10: the firmware table of the block type names no protocol"));

    // RegisterDriverProtocol maps failure to OS_EUNKNOWN.
    g_protocolResult = 0;
    CHECK(PlatformControllerRegisterDriverProtocol("TEST-CTRL", &g_driverProtocol) == OS_EOK);
    g_protocolResult = -5;
    CHECK(PlatformControllerRegisterDriverProtocol("TEST-CTRL", &g_driverProtocol) == OS_EUNKNOWN);
    printf("release all and protocol limits: passed\n");
}

// Option 1: a device that does DMA. Its DMA memory is set up after the
// ranges are mapped and before DeviceStart, Check runs on the started
// device, and teardown frees the memory before the ranges are released.
static void
TestStartDma(void)
{
    static const enum EventKind setupOrder[] = {
        EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
        EvOpenDma, EvStart, EvCheck, EvProtocol, EvEnable, EvOnStarted
    };
    static const enum EventKind teardownOrder[] = {
        EvDisable, EvRestore, EvCloseDma, EvRelease1, EvRelease0, EvStop
    };
    static const enum EventKind openFails[] = {
        EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
        EvOpenDma, EvRestore, EvCloseDma, EvRelease1, EvRelease0, EvStop
    };
    static const enum EventKind startFails[] = {
        EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
        EvOpenDma, EvStart, EvRestore, EvCloseDma, EvRelease1, EvRelease0, EvStop
    };
    static const enum EventKind prepareFails[] = { EvDescribe, EvPrepare, EvRestore };

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].StartMode = PlatformControllerStartDma;
    __Register(DEV_A, NULL);
    __ExpectEvents(setupOrder, sizeof(setupOrder) / sizeof(setupOrder[0]));
    CHECK(__Listed(DEV_A)->Stage == PlatformControllerStageStarted);
    g_eventCount = 0;
    PlatformControllerReleaseAll(&g_host);
    __ExpectEvents(teardownOrder, sizeof(teardownOrder) / sizeof(teardownOrder[0]));

    // A failed OpenDma: CloseDma frees what it set up part of the way.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].StartMode = PlatformControllerStartDma;
    g_openDmaResult = OS_EOOM;
    __Register(DEV_A, NULL);
    __ExpectEvents(openFails, sizeof(openFails) / sizeof(openFails[0]));
    CHECK(g_host.Devices.head == NULL);

    // A failed DeviceStart.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].StartMode = PlatformControllerStartDma;
    g_startResult = OS_EUNKNOWN;
    __Register(DEV_A, NULL);
    __ExpectEvents(startFails, sizeof(startFails) / sizeof(startFails[0]));
    CHECK(__Logged("starting the device failed"));

    // A device that was never prepared has no DMA memory to free.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].StartMode = PlatformControllerStartDma;
    g_prepareResult = OS_EUNKNOWN;
    __Register(DEV_A, NULL);
    __ExpectEvents(prepareFails, sizeof(prepareFails) / sizeof(prepareFails[0]));

    // A CloseDma that fails keeps the ranges mapped and the device prepared.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].StartMode = PlatformControllerStartDma;
    __Register(DEV_A, NULL);
    g_eventCount = 0;
    g_closeDmaResult = OS_EBUSY;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 3 && g_events[2] == EvCloseDma && __Listed(DEV_A)->RangesAcquired == 2);
    CHECK(__Logged("freeing the DMA memory failed"));
    g_closeDmaResult = OS_EOK;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_host.Devices.head == NULL);

    // Without the option there is no DeviceStart and no DMA hook.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    __Register(DEV_A, NULL);
    PlatformControllerReleaseAll(&g_host);
    CHECK(!__HasEvent(EvStart) && !__HasEvent(EvOpenDma) && !__HasEvent(EvCloseDma));
    printf("option: DeviceStart with DMA memory: passed\n");
}

// Option 2: deviced has nothing behind one kind of the set. Each kind is then
// enabled on its own, from the lowest bit up, and teardown disables the kinds
// deviced accepted.
static PlatformControllerDevice_t*
__EnableEachKindWith(
    _In_ enum PlatformControllerEnableMode mode,
    _In_ oserr_t                           gpio,
    _In_ oserr_t                           clock,
    _In_ oserr_t                           firmware)
{
    const uint32_t kinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_FIRMWARE;

    __ResetHost(sizeof(struct TestState), kinds, &g_proto1);
    g_types[0].EnableMode = mode;
    g_enableResult = OS_ENOENT;
    g_enableResultByKind[0] = gpio;
    g_enableResultByKind[1] = clock;
    g_enableResultByKind[2] = firmware;
    __Register(DEV_A, NULL);
    return __Listed(DEV_A);
}

// The values of the EvEnable events, in order.
static uint32_t
__EnableValues(
    _Out_ uint32_t* values)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_eventCount; i++) {
        if (g_events[i] == EvEnable) {
            values[count++] = g_eventValues[i];
        }
    }
    return count;
}

static void
TestEnableEachKind(void)
{
    const uint32_t              kinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_FIRMWARE;
    PlatformControllerDevice_t* device;
    uint32_t                    values[8];

    // No clock controller behind the device: GPIO and the firmware kind are
    // enabled, each on its own, and only those two are disabled.
    device = __EnableEachKindWith(PlatformControllerEnableEachKind, OS_EOK, OS_ENOENT, OS_EOK);
    CHECK(device != NULL && device->Enabled == PlatformControllerEnableOn);
    CHECK(device->ControllerKinds == (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_FIRMWARE));
    CHECK(__EnableValues(values) == 4);
    CHECK(values[0] == kinds && values[1] == DEVICE_CONTROLLER_GPIO && values[2] == DEVICE_CONTROLLER_CLOCK &&
          values[3] == DEVICE_CONTROLLER_FIRMWARE);
    CHECK(__Logged("TEST-CTRL 10: deviced has no clock controller behind this device"));
    CHECK(__HasEvent(EvOnStarted));
    g_eventCount = 0;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_events[0] == EvDisable && g_eventValues[0] == (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_FIRMWARE));
    CHECK(g_host.Devices.head == NULL);

    // Nothing behind any kind: the setup fails, and nothing is disabled.
    device = __EnableEachKindWith(PlatformControllerEnableEachKind, OS_ENOENT, OS_ENOENT, OS_ENOENT);
    CHECK(device == NULL && __EnableValues(values) == 4 && !__HasEvent(EvDisable));
    CHECK(__Logged("deviced has no controller of kinds 0x7 behind this device"));

    // Another refusal of a single kind ends the setup, and the kinds already
    // enabled are disabled again.
    device = __EnableEachKindWith(PlatformControllerEnableEachKind, OS_EOK, OS_EPERMISSIONS, OS_EOK);
    CHECK(device == NULL && __EnableValues(values) == 3);
    CHECK(__Logged("enabling the clock controller kind failed"));
    {
        bool disabled = false;

        for (uint32_t i = 0; i < g_eventCount; i++) {
            if (g_events[i] == EvDisable) {
                CHECK(g_eventValues[i] == DEVICE_CONTROLLER_GPIO);
                disabled = true;
            }
        }
        CHECK(disabled);
    }

    // Without the option an OS_ENOENT for the set ends the setup.
    device = __EnableEachKindWith(PlatformControllerEnableAll, OS_EOK, OS_ENOENT, OS_EOK);
    CHECK(device == NULL && __EnableValues(values) == 1 && values[0] == kinds);

    // A set that is accepted at once is never split.
    __ResetHost(sizeof(struct TestState), kinds, &g_proto1);
    g_types[0].EnableMode = PlatformControllerEnableEachKind;
    __Register(DEV_A, NULL);
    CHECK(__EnableValues(values) == 1 && __Listed(DEV_A)->ControllerKinds == kinds);
    PlatformControllerReleaseAll(&g_host);
    printf("option: enable each kind on its own: passed\n");
}

// Option 3: a hook that refuses a stop. It runs first, with its device's
// ServeLock held, and a refusal keeps the device serving without asking
// deviced anything.
static void
TestCanStop(void)
{
    PlatformControllerDevice_t* device;

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].Operations.CanStop = __HookCanStop;
    __Register(DEV_A, NULL);
    __Register(DEV_B, NULL);
    CHECK(!__HasEvent(EvCanStop));

    g_eventCount = 0;
    g_canStopResult = OS_EBUSY;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_eventCount == 2 && g_events[0] == EvCanStop && g_events[1] == EvCanStop);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL && device->Enabled == PlatformControllerEnableOn);
    PlatformControllerUnlock(&g_host, device);
    CHECK(__Logged("TEST-CTRL 10: the device refuses to stop (") && __Logged("it keeps serving"));

    g_eventCount = 0;
    g_canStopResult = OS_EOK;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_events[0] == EvCanStop && g_events[1] == EvDisable);
    CHECK(g_host.Devices.head == NULL);
    printf("option: a hook that refuses a stop: passed\n");
}

// Option 4: a device that serves without a register range. A range that
// cannot be mapped is logged, and the device serves with the ranges mapped
// before it. Teardown releases only those.
static void
TestOptionalRanges(void)
{
    static const enum EventKind setupOrder[] = {
        EvDescribe, EvPrepare, EvSelectRanges, EvAcquire0, EvAcquire1,
        EvCheck, EvProtocol, EvEnable, EvOnStarted
    };
    static const enum EventKind teardownOrder[] = {
        EvDisable, EvRestore, EvRelease0, EvStop
    };
    PlatformControllerDevice_t* device;

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].RangeMode = PlatformControllerRangesOptional;
    g_failAcquireOnce = true;
    __Register(DEV_A, NULL);
    __ExpectEvents(setupOrder, sizeof(setupOrder) / sizeof(setupOrder[0]));
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL && device->RangesAcquired == 1 && device->RangeCount == 1);
    PlatformControllerUnlock(&g_host, device);
    CHECK(__Logged("TEST-CTRL 10: acquiring register range 1 failed") && __Logged("serves without it"));
    g_eventCount = 0;
    PlatformControllerReleaseAll(&g_host);
    __ExpectEvents(teardownOrder, sizeof(teardownOrder) / sizeof(teardownOrder[0]));

    // No range at all: the device serves too.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_types[0].RangeMode = PlatformControllerRangesOptional;
    g_acquireResult[0] = OS_EPERMISSIONS;
    __Register(DEV_A, NULL);
    device = PlatformControllerLockServing(&g_host, DEV_A);
    CHECK(device != NULL && device->RangesAcquired == 0 && device->RangeCount == 0);
    PlatformControllerUnlock(&g_host, device);
    CHECK(!__HasEvent(EvAcquire1));
    PlatformControllerReleaseAll(&g_host);
    CHECK(!__HasEvent(EvRelease0) && g_host.Devices.head == NULL);

    // Without the option the same failure ends the setup.
    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_failAcquireOnce = true;
    __Register(DEV_A, NULL);
    CHECK(g_host.Devices.head == NULL && !__HasEvent(EvEnable));
    printf("option: register ranges the device serves without: passed\n");
}

// Check may narrow the controller kinds, and the narrowed kinds are the ones
// enabled and disabled.
static void
TestCheckNarrowsKinds(void)
{
    uint32_t values[8];

    __ResetHost(sizeof(struct TestState), KIND_TEST, &g_proto1);
    g_checkKinds = 0x1U;
    __Register(DEV_A, NULL);
    CHECK(__EnableValues(values) == 1 && values[0] == 0x1U);
    g_eventCount = 0;
    PlatformControllerReleaseAll(&g_host);
    CHECK(g_events[0] == EvDisable && g_eventValues[0] == 0x1U);
    printf("check narrows the controller kinds: passed\n");
}

int
main(void)
{
    TestSetupTeardownOrderAndServeDuringEnable();
    TestBlockTable();
    TestDisableBusyAndEnoent();
    TestPartialSetupRollback();
    TestRollbackResumedAtStop();
    TestReleaseAllAndProtocolLimits();
    TestStartDma();
    TestEnableEachKind();
    TestCanStop();
    TestOptionalRanges();
    TestCheckNarrowsKinds();
    printf("platform controller host tests: passed\n");
    return 0;
}
