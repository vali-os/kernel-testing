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
 * Host test of the module and the contract adapters of the shared
 * controller host (modules/platform/common/controller-module.c and
 * contract-*.c), driven with fake chip tables. For each contract: a device
 * that is unknown or does not serve answers OS_ENOENT without a chip call, a
 * type without the table and a table without the function answer
 * OS_ENOTSUPPORTED, the arguments of the request reach the chip converted
 * (direction, enabled, bias, assert and deassert), the chip's results reach
 * the answer, the chip runs with the service lock held and the answer is
 * sent after it was released, exactly once, and a failed send is logged.
 * The module part checks the entry points and the driver contract handlers
 * that PLATFORM_CONTROLLER_MODULE defines, and the lookup by the identities
 * of the description.
 *
 * The locks are pthread mutexes, so requests can run on threads of their
 * own as jobs of the scheduler would: a request to one device runs while a
 * request to another device waits inside its chip function, a second
 * request to the same device waits for the first, and the teardown of a
 * device waits for its running request and does not free the record under
 * it.
 */

#define _GNU_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ddk/platform/controller-module.h>
#include <ctt_clock_service_server.h>
#include <ctt_firmware_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_pins_service_server.h>
#include <ctt_power_domain_service_server.h>
#include <ctt_reset_service_server.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware_node.h>
#include <ddk/devices/resources.h>
#include <os/syslog.h>
#include <os/usched/mutex.h>

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define DEV_A       20U
#define DEV_B       21U
#define DEV_UNKNOWN 99U
#define MAX_MUTEXES 64U

/////////////////////////////////////////////////////////////////////////////
// Log, locks and gracht

static char g_log[1 << 14];
static size_t g_logLength;

static pthread_mutex_t g_logLock = PTHREAD_MUTEX_INITIALIZER;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    int     written;

    (void)level;
    pthread_mutex_lock(&g_logLock);
    va_start(arguments, format);
    written = vsnprintf(g_log + g_logLength, sizeof(g_log) - g_logLength, format, arguments);
    va_end(arguments);
    if (written > 0 && g_logLength + (size_t)written + 1 < sizeof(g_log)) {
        g_logLength += (size_t)written;
        g_log[g_logLength++] = '\n';
        g_log[g_logLength] = '\0';
    }
    pthread_mutex_unlock(&g_logLock);
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_log, text) != NULL;
}

// Each usched lock is a pthread mutex, with the thread that holds it, so a
// lock taken twice by one thread, or let go by another, fails a CHECK.
static struct {
    struct usched_mtx* Mutex;
    pthread_mutex_t    Lock;
    pthread_t          Owner;
    bool               Held;
    // Threads that called usched_mtx_lock and do not hold the lock yet. A
    // test waits for this to know a request is stuck on a lock, instead of
    // guessing from how long it took.
    int                Waiters;
} g_mutexes[MAX_MUTEXES];
static uint32_t        g_mutexCount;
static pthread_mutex_t g_mutexRegistry = PTHREAD_MUTEX_INITIALIZER;

static uint32_t
__MutexIndex(
    _In_ struct usched_mtx* mutex)
{
    uint32_t index;

    pthread_mutex_lock(&g_mutexRegistry);
    for (index = 0; index < g_mutexCount; index++) {
        if (g_mutexes[index].Mutex == mutex) {
            break;
        }
    }
    pthread_mutex_unlock(&g_mutexRegistry);
    CHECK(index < g_mutexCount);
    return index;
}

// Whether this thread holds mutex.
static bool
__HeldHere(
    _In_ struct usched_mtx* mutex)
{
    uint32_t index = __MutexIndex(mutex);

    return g_mutexes[index].Held && pthread_equal(g_mutexes[index].Owner, pthread_self());
}

// Whether this thread holds a lock of the requests: the list lock or the
// ServeLock of a device. The host's Lock does not count.
static bool
__ServiceLockHeld(void)
{
    struct usched_mtx* hostLock = &PlatformControllerModuleHost()->Lock;
    bool               held = false;

    pthread_mutex_lock(&g_mutexRegistry);
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Mutex != hostLock && g_mutexes[i].Held && pthread_equal(g_mutexes[i].Owner, pthread_self())) {
            held = true;
        }
    }
    pthread_mutex_unlock(&g_mutexRegistry);
    return held;
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    CHECK(type == USCHED_MUTEX_PLAIN);
    pthread_mutex_lock(&g_mutexRegistry);
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Mutex == mutex) {
            CHECK(!g_mutexes[i].Held);
            pthread_mutex_unlock(&g_mutexRegistry);
            return;
        }
    }
    CHECK(g_mutexCount < MAX_MUTEXES);
    g_mutexes[g_mutexCount].Mutex = mutex;
    pthread_mutex_init(&g_mutexes[g_mutexCount].Lock, NULL);
    g_mutexes[g_mutexCount].Held = false;
    g_mutexCount++;
    pthread_mutex_unlock(&g_mutexRegistry);
}

// The lock whose release by g_pauseThread makes that thread wait for
// g_pause (see TestTeardownWaits). Another thread that lets go of the same
// lock, such as the teardown in __SetServe, does not pause.
static struct usched_mtx* g_pauseAfter;
static pthread_t          g_pauseThread;
static void __PauseAfterUnlock(void);

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    uint32_t index = __MutexIndex(mutex);

    CHECK(!__HeldHere(mutex));
    __atomic_add_fetch(&g_mutexes[index].Waiters, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&g_mutexes[index].Lock);
    __atomic_sub_fetch(&g_mutexes[index].Waiters, 1, __ATOMIC_SEQ_CST);
    g_mutexes[index].Owner = pthread_self();
    g_mutexes[index].Held = true;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    uint32_t index = __MutexIndex(mutex);

    CHECK(__HeldHere(mutex));
    g_mutexes[index].Held = false;
    pthread_mutex_unlock(&g_mutexes[index].Lock);
    if (mutex == __atomic_load_n(&g_pauseAfter, __ATOMIC_SEQ_CST) && pthread_equal(pthread_self(), g_pauseThread)) {
        __atomic_store_n(&g_pauseAfter, NULL, __ATOMIC_SEQ_CST);
        __PauseAfterUnlock();
    }
}

// The host's UsersDone. One condition is enough for the one host.
// g_usersDoneWaits counts the calls of usched_cnd_wait, so a test knows that
// the teardown waits for the Users of a record.
static pthread_cond_t g_usersDone = PTHREAD_COND_INITIALIZER;
static int            g_usersDoneWaits;

void
usched_cnd_init(
    _In_ struct usched_cnd* condition)
{
    (void)condition;
}

void
usched_cnd_wait(
    _In_ struct usched_cnd* condition,
    _In_ struct usched_mtx* mutex)
{
    uint32_t index = __MutexIndex(mutex);

    (void)condition;
    CHECK(__HeldHere(mutex));
    g_mutexes[index].Held = false;
    __atomic_add_fetch(&g_usersDoneWaits, 1, __ATOMIC_SEQ_CST);
    pthread_cond_wait(&g_usersDone, &g_mutexes[index].Lock);
    g_mutexes[index].Owner = pthread_self();
    g_mutexes[index].Held = true;
}

void
usched_cnd_notify_all(
    _In_ struct usched_cnd* condition)
{
    (void)condition;
    pthread_cond_broadcast(&g_usersDone);
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

static gracht_server_t* const g_server = (gracht_server_t*)0x4321;
gracht_protocol_t ctt_driver_server_protocol = { .id = 1 };
gracht_protocol_t ctt_gpio_server_protocol = { .id = 2 };
gracht_protocol_t ctt_clock_server_protocol = { .id = 3 };
gracht_protocol_t ctt_pins_server_protocol = { .id = 4 };
gracht_protocol_t ctt_reset_server_protocol = { .id = 5 };
gracht_protocol_t ctt_power_domain_server_protocol = { .id = 6 };
gracht_protocol_t ctt_firmware_server_protocol = { .id = 7 };
static uint32_t   g_protocolIds[16];
static uint32_t   g_protocolCount;
static int        g_driverProtocolResult;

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
    CHECK(server == g_server && g_protocolCount < 16U);
    g_protocolIds[g_protocolCount++] = protocol->id;
    if (protocol == &ctt_driver_server_protocol) {
        return g_driverProtocolResult;
    }
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// deviced. Setup has nothing to map and nothing to start.

static uint32_t g_enableKinds;

oserr_t
DeviceSetStage(
    _In_ uuid_t           deviceId,
    _In_ enum DeviceStage stage)
{
    (void)deviceId;
    CHECK(stage == DevicePrepare || stage == DeviceStop);
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* io)
{
    (void)io;
    CHECK(false);
    return OS_EUNKNOWN;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* io)
{
    (void)io;
    CHECK(false);
    return OS_EUNKNOWN;
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   deviceId,
    _In_ uint32_t kinds)
{
    (void)deviceId;
    g_enableKinds = kinds;
    return OS_EOK;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   deviceId,
    _In_ uint32_t kinds)
{
    (void)deviceId;
    CHECK(kinds != 0);
    g_enableKinds = 0;
    return OS_EOK;
}

// The test types have no compatible, so no node is read.
oserr_t
DeviceFirmwareNodeRead(
    _In_  uuid_t                device,
    _Out_ DeviceFirmwareNode_t* node)
{
    (void)device;
    (void)node;
    CHECK(false);
    return OS_ENOTSUPPORTED;
}

void
DeviceFirmwareNodeDestroy(
    _In_ DeviceFirmwareNode_t* node)
{
    (void)node;
    CHECK(false);
}

const uint8_t*
DeviceFirmwareNodeProperty(
    _In_      const DeviceFirmwareNode_t* node,
    _In_      const char*                 name,
    _Out_Opt_ uint32_t*                   length)
{
    (void)node;
    (void)name;
    (void)length;
    CHECK(false);
    return NULL;
}

/////////////////////////////////////////////////////////////////////////////
// The answers. Each must come after the service lock was released.

struct TestMessage {
    int                   Answers;
    oserr_t               Result;
    uint64_t              Value;
    uint32_t              Kind;
    struct gracht_message Base;
};

static int g_sendResult;

static int
__Answer(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result,
    _In_ uint64_t               value)
{
    struct TestMessage* test = (struct TestMessage*)((char*)message - offsetof(struct TestMessage, Base));

    CHECK(!__ServiceLockHeld());
    test->Answers++;
    test->Result = result;
    test->Value = value;
    return g_sendResult;
}

int ctt_gpio_set_direction_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_set_value_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_get_value_response(struct gracht_message* m, oserr_t r, uint32_t v) { return __Answer(m, r, v); }
int ctt_gpio_interrupt_route_response(struct gracht_message* m, oserr_t r, enum ctt_gpio_route k, uint32_t i)
{
    struct TestMessage* test = (struct TestMessage*)((char*)m - offsetof(struct TestMessage, Base));

    test->Kind = (uint32_t)k;
    return __Answer(m, r, i);
}
int ctt_gpio_interrupt_connect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_interrupt_disconnect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_clock_get_enabled_response(struct gracht_message* m, oserr_t r, uint8_t v) { return __Answer(m, r, v); }
int ctt_clock_set_enabled_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_clock_get_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { return __Answer(m, r, v); }
int ctt_clock_set_min_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { return __Answer(m, r, v); }
int ctt_pins_apply_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_pins_restore_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_reset_assert_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_reset_deassert_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_power_domain_set_enabled_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_firmware_stop_display_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_driver_ioctl_response(struct gracht_message* m, uint8_t* d, uint32_t c, oserr_t r)
{
    CHECK(d == NULL && c == 0);
    return __Answer(m, r, 0);
}

/////////////////////////////////////////////////////////////////////////////
// The fake chip. Every function checks that it runs on the device's state
// with the service lock held, records its arguments and answers g_chip.

struct TestState {
    uint32_t           Marker;
    uuid_t             DeviceId;
    struct usched_mtx* ServeLock;
};

static struct {
    const char*          Name;
    uint32_t             Calls;
    uint64_t             First;
    uint64_t             Second;
    bool                 Flag;
    const char*          Text;
    const char*          Text2;
    enum PlatformPinBias Bias;
} g_call;

static struct {
    oserr_t  Result;
    uint64_t Value;
    bool     Enabled;
} g_chip;

static void
__Called(
    _In_ void*       state,
    _In_ const char* name)
{
    CHECK(state != NULL && ((struct TestState*)state)->Marker == 0x5a5a5a5aU);
    // The chip runs with its device's ServeLock and without the list lock.
    CHECK(!__HeldHere(&PlatformControllerModuleHost()->ListLock));
    CHECK(__HeldHere(((struct TestState*)state)->ServeLock));
    g_call.Name = name;
    g_call.Calls++;
}

static oserr_t
__GpioSetDirection(void* state, uint32_t line, bool output, uint32_t value)
{
    __Called(state, "SetDirection");
    g_call.First = line;
    g_call.Flag = output;
    g_call.Second = value;
    return g_chip.Result;
}

static oserr_t
__GpioSetValue(void* state, uint32_t line, uint32_t value)
{
    __Called(state, "SetValue");
    g_call.First = line;
    g_call.Second = value;
    return g_chip.Result;
}

// A request whose chip function waits until the test lets it go, as a chip
// call that takes long (the display stop takes up to 3 seconds). The next
// GetValue of Device waits once.
static struct {
    pthread_mutex_t Lock;
    pthread_cond_t  Changed;
    uuid_t          Device;
    int             Entered;
    int             Released;
} g_gate = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, UUID_INVALID, 0, 0 };

// The thread that let go of g_pauseAfter waits here until the test lets it
// go, before it leaves the Users of its device.
static struct {
    pthread_mutex_t Lock;
    pthread_cond_t  Changed;
    int             Paused;
    int             Released;
} g_pause = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 };

static void
__WaitAtGate(
    _In_ uuid_t deviceId)
{
    pthread_mutex_lock(&g_gate.Lock);
    if (g_gate.Device == deviceId && !g_gate.Entered) {
        g_gate.Entered = 1;
        pthread_cond_broadcast(&g_gate.Changed);
        while (!g_gate.Released) {
            pthread_cond_wait(&g_gate.Changed, &g_gate.Lock);
        }
    }
    pthread_mutex_unlock(&g_gate.Lock);
}

static void
__PauseAfterUnlock(void)
{
    pthread_mutex_lock(&g_pause.Lock);
    g_pause.Paused = 1;
    pthread_cond_broadcast(&g_pause.Changed);
    while (!g_pause.Released) {
        pthread_cond_wait(&g_pause.Changed, &g_pause.Lock);
    }
    pthread_mutex_unlock(&g_pause.Lock);
}

static oserr_t
__GpioGetValue(void* state, uint32_t line, uint32_t* valueOut)
{
    __Called(state, "GetValue");
    __WaitAtGate(((struct TestState*)state)->DeviceId);
    g_call.First = line;
    *valueOut = (uint32_t)g_chip.Value;
    return g_chip.Result;
}

static oserr_t
__GpioRoute(void* state, uint32_t pin, uint32_t flags, uint32_t* resourceOut)
{
    __Called(state, "InterruptRoute");
    g_call.First = pin;
    g_call.Second = flags;
    *resourceOut = (uint32_t)g_chip.Value;
    return g_chip.Result;
}

static oserr_t
__GpioConnect(void* state, uint32_t pin, uint32_t flags, uint32_t line)
{
    __Called(state, "InterruptConnect");
    g_call.First = pin;
    g_call.Second = ((uint64_t)flags << 32) | line;
    return g_chip.Result;
}

static oserr_t
__GpioDisconnect(void* state, uint32_t pin)
{
    __Called(state, "InterruptDisconnect");
    g_call.First = pin;
    return g_chip.Result;
}

static oserr_t
__ClockGetEnabled(void* state, uint32_t clock, bool* enabledOut)
{
    __Called(state, "GetEnabled");
    g_call.First = clock;
    *enabledOut = g_chip.Enabled;
    return g_chip.Result;
}

static oserr_t
__ClockSetEnabled(void* state, uint32_t clock, bool enabled)
{
    __Called(state, "SetEnabled");
    g_call.First = clock;
    g_call.Flag = enabled;
    return g_chip.Result;
}

static oserr_t
__ClockGetRate(void* state, uint32_t clock, uint64_t* rateOut)
{
    __Called(state, "GetRate");
    g_call.First = clock;
    *rateOut = g_chip.Value;
    return g_chip.Result;
}

static oserr_t
__ClockSetMinRate(void* state, uint32_t clock, uint64_t minimum, uint64_t* rateOut)
{
    __Called(state, "SetMinRate");
    g_call.First = clock;
    g_call.Second = minimum;
    *rateOut = g_chip.Value;
    return g_chip.Result;
}

static oserr_t
__PinsApply(void* state, const char* pin, const char* function, enum PlatformPinBias bias)
{
    __Called(state, "Apply");
    g_call.Text = pin;
    g_call.Text2 = function;
    g_call.Bias = bias;
    return g_chip.Result;
}

static oserr_t
__PinsRestore(void* state, const char* pin)
{
    __Called(state, "Restore");
    g_call.Text = pin;
    return g_chip.Result;
}

static oserr_t
__ResetSet(void* state, uint32_t line, bool asserted)
{
    __Called(state, "ResetSet");
    g_call.First = line;
    g_call.Flag = asserted;
    return g_chip.Result;
}

static oserr_t
__DomainSetEnabled(void* state, uint32_t domain, bool enabled)
{
    __Called(state, "DomainSetEnabled");
    g_call.First = domain;
    g_call.Flag = enabled;
    return g_chip.Result;
}

static oserr_t
__StopDisplay(void* state)
{
    __Called(state, "StopDisplay");
    return g_chip.Result;
}

static PlatformGpioOperations_t g_gpio = {
    PLATFORM_GPIO_PROTOCOL,
    .SetDirection = __GpioSetDirection,
    .SetValue = __GpioSetValue,
    .GetValue = __GpioGetValue,
    .InterruptRoute = __GpioRoute,
    .InterruptConnect = __GpioConnect,
    .InterruptDisconnect = __GpioDisconnect
};
static PlatformClockOperations_t g_clock = {
    PLATFORM_CLOCK_PROTOCOL,
    .GetEnabled = __ClockGetEnabled,
    .SetEnabled = __ClockSetEnabled,
    .GetRate = __ClockGetRate,
    .SetMinRate = __ClockSetMinRate
};
static PlatformPinsOperations_t g_pins = {
    PLATFORM_PINS_PROTOCOL,
    .Apply = __PinsApply,
    .Restore = __PinsRestore
};
static PlatformResetOperations_t g_reset = {
    PLATFORM_RESET_PROTOCOL,
    .Set = __ResetSet
};
static PlatformPowerDomainOperations_t g_powerDomain = {
    PLATFORM_POWER_DOMAIN_PROTOCOL,
    .SetEnabled = __DomainSetEnabled
};
static PlatformFirmwareOperations_t g_firmware = {
    PLATFORM_FIRMWARE_PROTOCOL,
    .StopDisplay = __StopDisplay
};
static const PlatformGpioOperations_t g_gpioFull = {
    PLATFORM_GPIO_PROTOCOL,
    .SetDirection = __GpioSetDirection,
    .SetValue = __GpioSetValue,
    .GetValue = __GpioGetValue,
    .InterruptRoute = __GpioRoute,
    .InterruptConnect = __GpioConnect,
    .InterruptDisconnect = __GpioDisconnect
};

static oserr_t
__Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    struct TestState* state = device->State;

    state->Marker = 0x5a5a5a5aU;
    state->DeviceId = device->DeviceId;
    state->ServeLock = &device->ServeLock;
    if (context != NULL) {
        OSSysLogWrite(OSSYSLOGLEVEL_DEBUG, "context %s", (const char*)context);
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The module under test

static PlatformControllerBlockType_t g_types[1];

static PlatformControllerModule_t g_module = {
    .LogTag = "TEST-ADAPTER",
    .Types = g_types,
    .TypeCount = 1,
    .Description = PlatformControllerDescriptionPlatform
};

PLATFORM_CONTROLLER_MODULE(g_module)

// The compatible list of the test devices: the type's compatible is the
// second entry.
static const char g_compatibles[] = "test,other\0test,adapter";

// Sends register_device for a platform device with a compatible list, as
// deviced does.
static void
__RegisterPlatform(
    _In_ uuid_t      deviceId,
    _In_ const char* compatibles,
    _In_ uint32_t    length)
{
    struct sys_device  description = { 0 };
    struct TestMessage message = { 0 };

    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.id = deviceId;
    description.content.platform.compatibles = (uint8_t*)compatibles;
    description.content.platform.compatibles_count = length;
    ctt_driver_register_device_invocation(&message.Base, &description);
    CHECK(message.Answers == 0);
}

// Loads the module with one type that sets the tables named by kinds, and
// registers DEV_A. Every table starts with all of its functions.
static void
__Load(
    _In_ uint32_t kinds)
{
    struct TestMessage message = { 0 };

    CHECK(PlatformControllerModuleHost()->Devices.head == NULL);
    g_logLength = 0;
    g_log[0] = '\0';
    g_protocolCount = 0;
    g_sendResult = 0;
    g_driverProtocolResult = 0;
    memset(&g_call, 0, sizeof(g_call));
    memset(&g_chip, 0, sizeof(g_chip));
    g_gpio = g_gpioFull;
    g_clock.GetEnabled = __ClockGetEnabled;
    g_clock.SetEnabled = __ClockSetEnabled;
    g_clock.GetRate = __ClockGetRate;
    g_clock.SetMinRate = __ClockSetMinRate;
    g_pins.Apply = __PinsApply;
    g_pins.Restore = __PinsRestore;
    g_reset.Set = __ResetSet;
    g_powerDomain.SetEnabled = __DomainSetEnabled;
    g_firmware.StopDisplay = __StopDisplay;

    memset(&g_types[0], 0, sizeof(g_types[0]));
    g_types[0].Compatible = "test,adapter";
    g_types[0].AcpiId = "TEST0001";
    g_types[0].StateSize = sizeof(struct TestState);
    g_types[0].Operations.Describe = __Describe;
    g_types[0].Gpio = (kinds & DEVICE_CONTROLLER_GPIO) ? &g_gpio : NULL;
    g_types[0].Clock = (kinds & DEVICE_CONTROLLER_CLOCK) ? &g_clock : NULL;
    g_types[0].Pins = (kinds & DEVICE_CONTROLLER_PINS) ? &g_pins : NULL;
    g_types[0].Reset = (kinds & DEVICE_CONTROLLER_RESET) ? &g_reset : NULL;
    g_types[0].PowerDomain = (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) ? &g_powerDomain : NULL;
    g_types[0].Firmware = (kinds & DEVICE_CONTROLLER_FIRMWARE) ? &g_firmware : NULL;

    CHECK(OnLoad() == OS_EOK);
    __RegisterPlatform(DEV_A, g_compatibles, sizeof(g_compatibles));
    CHECK(message.Answers == 0);
    CHECK(g_enableKinds == kinds);
}

static void
__Unload(void)
{
    OnUnload();
    CHECK(PlatformControllerModuleHost()->Devices.head == NULL);
    CHECK(!__ServiceLockHeld());
}

// The device of DEV_A stops serving, as it does during its teardown.
static void
__StopServing(void)
{
    PlatformControllerDevice_t* device = list_find_value(&PlatformControllerModuleHost()->Devices, (void*)(uintptr_t)DEV_A);

    CHECK(device != NULL);
    device->Serve = PlatformControllerServeOff;
}

// Checks one answer: exactly one, after the lock was released, without a
// chip call when calls is 0.
static void
__Expect(
    _In_ const struct TestMessage* message,
    _In_ oserr_t                   result,
    _In_ uint32_t                  calls)
{
    CHECK(message->Answers == 1);
    CHECK(message->Result == result);
    CHECK(g_call.Calls == calls);
    CHECK(!__ServiceLockHeld());
}

/////////////////////////////////////////////////////////////////////////////
// The tests

static void
TestGpio(void)
{
    struct TestMessage m;

    __Load(DEVICE_CONTROLLER_GPIO);
    CHECK(g_protocolCount == 2 && g_protocolIds[1] == ctt_gpio_server_protocol.id);

    // Direction: an output gets its level, an input gets 0, anything else
    // is refused before the chip.
    m = (struct TestMessage) { 0 };
    ctt_gpio_set_direction_invocation(&m.Base, DEV_A, 7, CTT_GPIO_DIRECTION_OUTPUT, 1);
    __Expect(&m, OS_EOK, 1);
    CHECK(g_call.First == 7 && g_call.Flag && g_call.Second == 1);
    m = (struct TestMessage) { 0 };
    ctt_gpio_set_direction_invocation(&m.Base, DEV_A, 8, CTT_GPIO_DIRECTION_INPUT, 1);
    __Expect(&m, OS_EOK, 2);
    CHECK(g_call.First == 8 && !g_call.Flag && g_call.Second == 0);
    m = (struct TestMessage) { 0 };
    ctt_gpio_set_direction_invocation(&m.Base, DEV_A, 8, (enum ctt_gpio_direction)9, 1);
    __Expect(&m, OS_EINVALPARAMS, 2);

    // Level, read and the chip's error.
    m = (struct TestMessage) { 0 };
    g_chip.Result = OS_EDEVFAULT;
    ctt_gpio_set_value_invocation(&m.Base, DEV_A, 3, 1);
    __Expect(&m, OS_EDEVFAULT, 3);
    CHECK(strcmp(g_call.Name, "SetValue") == 0 && g_call.First == 3 && g_call.Second == 1);
    g_chip.Result = OS_EOK;
    g_chip.Value = 1;
    m = (struct TestMessage) { 0 };
    ctt_gpio_get_value_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_EOK, 4);
    CHECK(m.Value == 1 && g_call.First == 4);

    // Interrupt calls: always a direct route, the resource as the chip left
    // it, also with a failure.
    g_chip.Value = 11;
    g_chip.Result = OS_ENOTSUPPORTED;
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_route_invocation(&m.Base, DEV_A, 0x2C0, 0x2);
    __Expect(&m, OS_ENOTSUPPORTED, 5);
    CHECK(m.Kind == CTT_GPIO_ROUTE_DIRECT && m.Value == 11 && g_call.First == 0x2C0 && g_call.Second == 0x2);
    g_chip.Result = OS_EOK;
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_connect_invocation(&m.Base, DEV_A, 0x2C0, 0x2, 751);
    __Expect(&m, OS_EOK, 6);
    CHECK(g_call.First == 0x2C0 && g_call.Second == (((uint64_t)0x2 << 32) | 751));
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_disconnect_invocation(&m.Base, DEV_A, 0x2C0);
    __Expect(&m, OS_EOK, 7);
    CHECK(strcmp(g_call.Name, "InterruptDisconnect") == 0);

    // A table without the function: OS_ENOTSUPPORTED, also the route.
    g_gpio.SetValue = NULL;
    g_gpio.InterruptRoute = NULL;
    m = (struct TestMessage) { 0 };
    ctt_gpio_set_value_invocation(&m.Base, DEV_A, 3, 1);
    __Expect(&m, OS_ENOTSUPPORTED, 7);
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_route_invocation(&m.Base, DEV_A, 0x2C0, 0);
    __Expect(&m, OS_ENOTSUPPORTED, 7);
    CHECK(m.Kind == CTT_GPIO_ROUTE_DIRECT && m.Value == 0);
    g_gpio.SetDirection = NULL;
    m = (struct TestMessage) { 0 };
    ctt_gpio_set_direction_invocation(&m.Base, DEV_A, 8, (enum ctt_gpio_direction)9, 1);
    __Expect(&m, OS_ENOTSUPPORTED, 7);

    // An unknown device, and a device that does not serve: OS_ENOENT.
    m = (struct TestMessage) { 0 };
    ctt_gpio_get_value_invocation(&m.Base, DEV_UNKNOWN, 4);
    __Expect(&m, OS_ENOENT, 7);
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_disconnect_invocation(&m.Base, DEV_UNKNOWN, 4);
    __Expect(&m, OS_ENOENT, 7);

    // A failed send is logged, and the lock is free afterwards.
    g_sendResult = -3;
    m = (struct TestMessage) { 0 };
    ctt_gpio_get_value_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_EOK, 8);
    CHECK(__Logged("TEST-ADAPTER 20: sending the GPIO read answer failed: -3"));
    g_sendResult = 0;

    __StopServing();
    m = (struct TestMessage) { 0 };
    ctt_gpio_get_value_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_ENOENT, 8);
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_connect_invocation(&m.Base, DEV_A, 0x2C0, 0x2, 751);
    __Expect(&m, OS_ENOENT, 8);
    __Unload();

    // A type without the GPIO table.
    __Load(DEVICE_CONTROLLER_CLOCK);
    m = (struct TestMessage) { 0 };
    ctt_gpio_set_direction_invocation(&m.Base, DEV_A, 7, CTT_GPIO_DIRECTION_OUTPUT, 1);
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    m = (struct TestMessage) { 0 };
    ctt_gpio_interrupt_route_invocation(&m.Base, DEV_A, 0x2C0, 0);
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    __Unload();
    printf("gpio adapter: passed\n");
}

static void
TestClock(void)
{
    struct TestMessage m;

    __Load(DEVICE_CONTROLLER_CLOCK);
    g_chip.Enabled = true;
    m = (struct TestMessage) { 0 };
    ctt_clock_get_enabled_invocation(&m.Base, DEV_A, 12);
    __Expect(&m, OS_EOK, 1);
    CHECK(m.Value == 1 && g_call.First == 12);
    g_chip.Enabled = false;
    m = (struct TestMessage) { 0 };
    ctt_clock_get_enabled_invocation(&m.Base, DEV_A, 12);
    __Expect(&m, OS_EOK, 2);
    CHECK(m.Value == 0);

    // Any non-zero byte switches the clock on.
    m = (struct TestMessage) { 0 };
    ctt_clock_set_enabled_invocation(&m.Base, DEV_A, 5, 7);
    __Expect(&m, OS_EOK, 3);
    CHECK(g_call.First == 5 && g_call.Flag);
    m = (struct TestMessage) { 0 };
    ctt_clock_set_enabled_invocation(&m.Base, DEV_A, 5, 0);
    __Expect(&m, OS_EOK, 4);
    CHECK(!g_call.Flag);

    g_chip.Value = 125000000ULL;
    m = (struct TestMessage) { 0 };
    ctt_clock_get_rate_invocation(&m.Base, DEV_A, 16);
    __Expect(&m, OS_EOK, 5);
    CHECK(m.Value == 125000000ULL && g_call.First == 16);
    g_chip.Value = 200000000ULL;
    g_chip.Result = OS_EDEVFAULT;
    m = (struct TestMessage) { 0 };
    ctt_clock_set_min_rate_invocation(&m.Base, DEV_A, 12, 150000000ULL);
    __Expect(&m, OS_EDEVFAULT, 6);
    CHECK(m.Value == 200000000ULL && g_call.First == 12 && g_call.Second == 150000000ULL);
    g_chip.Result = OS_EOK;

    g_clock.SetMinRate = NULL;
    m = (struct TestMessage) { 0 };
    ctt_clock_set_min_rate_invocation(&m.Base, DEV_A, 12, 1);
    __Expect(&m, OS_ENOTSUPPORTED, 6);
    CHECK(m.Value == 0);
    m = (struct TestMessage) { 0 };
    ctt_clock_get_rate_invocation(&m.Base, DEV_UNKNOWN, 16);
    __Expect(&m, OS_ENOENT, 6);
    g_sendResult = -4;
    m = (struct TestMessage) { 0 };
    ctt_clock_set_enabled_invocation(&m.Base, DEV_A, 5, 1);
    __Expect(&m, OS_EOK, 7);
    CHECK(__Logged("TEST-ADAPTER 20: sending the clock switch answer failed: -4"));
    g_sendResult = 0;
    __StopServing();
    m = (struct TestMessage) { 0 };
    ctt_clock_get_enabled_invocation(&m.Base, DEV_A, 12);
    __Expect(&m, OS_ENOENT, 7);
    __Unload();

    __Load(DEVICE_CONTROLLER_GPIO);
    m = (struct TestMessage) { 0 };
    ctt_clock_get_rate_invocation(&m.Base, DEV_A, 16);
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    __Unload();
    printf("clock adapter: passed\n");
}

static void
TestPins(void)
{
    static const struct {
        enum ctt_pin_bias    Wire;
        enum PlatformPinBias Chip;
    } biases[] = {
        { CTT_PIN_BIAS_UNCHANGED, PlatformPinBiasUnchanged },
        { CTT_PIN_BIAS_NONE, PlatformPinBiasNone },
        { CTT_PIN_BIAS_PULL_UP, PlatformPinBiasPullUp },
        { CTT_PIN_BIAS_PULL_DOWN, PlatformPinBiasPullDown }
    };
    struct TestMessage m;

    __Load(DEVICE_CONTROLLER_PINS);
    for (uint32_t i = 0; i < sizeof(biases) / sizeof(biases[0]); i++) {
        m = (struct TestMessage) { 0 };
        ctt_pins_apply_invocation(&m.Base, DEV_A, "gpio14", "uart0", biases[i].Wire);
        __Expect(&m, OS_EOK, i + 1);
        CHECK(strcmp(g_call.Text, "gpio14") == 0 && strcmp(g_call.Text2, "uart0") == 0);
        CHECK(g_call.Bias == biases[i].Chip);
    }

    // A bias the contract does not have is refused before the chip.
    m = (struct TestMessage) { 0 };
    ctt_pins_apply_invocation(&m.Base, DEV_A, "gpio14", "uart0", (enum ctt_pin_bias)99);
    __Expect(&m, OS_EINVALPARAMS, 4);

    g_chip.Result = OS_ENOENT;
    m = (struct TestMessage) { 0 };
    ctt_pins_restore_invocation(&m.Base, DEV_A, "gpio14");
    __Expect(&m, OS_ENOENT, 5);
    CHECK(strcmp(g_call.Name, "Restore") == 0 && strcmp(g_call.Text, "gpio14") == 0);
    g_chip.Result = OS_EOK;

    g_pins.Apply = NULL;
    m = (struct TestMessage) { 0 };
    ctt_pins_apply_invocation(&m.Base, DEV_A, "gpio14", "uart0", (enum ctt_pin_bias)99);
    __Expect(&m, OS_ENOTSUPPORTED, 5);
    m = (struct TestMessage) { 0 };
    ctt_pins_restore_invocation(&m.Base, DEV_UNKNOWN, "gpio14");
    __Expect(&m, OS_ENOENT, 5);
    g_sendResult = -5;
    m = (struct TestMessage) { 0 };
    ctt_pins_restore_invocation(&m.Base, DEV_A, "gpio14");
    __Expect(&m, OS_EOK, 6);
    CHECK(__Logged("TEST-ADAPTER 20: sending the pin restore answer failed: -5"));
    g_sendResult = 0;
    __StopServing();
    m = (struct TestMessage) { 0 };
    ctt_pins_restore_invocation(&m.Base, DEV_A, "gpio14");
    __Expect(&m, OS_ENOENT, 6);
    __Unload();

    __Load(DEVICE_CONTROLLER_GPIO);
    m = (struct TestMessage) { 0 };
    ctt_pins_restore_invocation(&m.Base, DEV_A, "gpio14");
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    __Unload();
    printf("pins adapter: passed\n");
}

static void
TestReset(void)
{
    struct TestMessage m;

    __Load(DEVICE_CONTROLLER_RESET);
    m = (struct TestMessage) { 0 };
    ctt_reset_assert_invocation(&m.Base, DEV_A, 3);
    __Expect(&m, OS_EOK, 1);
    CHECK(g_call.First == 3 && g_call.Flag);
    g_chip.Result = OS_EINVALPARAMS;
    m = (struct TestMessage) { 0 };
    ctt_reset_deassert_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_EINVALPARAMS, 2);
    CHECK(g_call.First == 4 && !g_call.Flag);
    g_chip.Result = OS_EOK;

    m = (struct TestMessage) { 0 };
    ctt_reset_assert_invocation(&m.Base, DEV_UNKNOWN, 3);
    __Expect(&m, OS_ENOENT, 2);
    g_sendResult = -6;
    m = (struct TestMessage) { 0 };
    ctt_reset_deassert_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_EOK, 3);
    CHECK(__Logged("TEST-ADAPTER 20: sending the reset deassert answer failed: -6"));
    m = (struct TestMessage) { 0 };
    ctt_reset_assert_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_EOK, 4);
    CHECK(__Logged("TEST-ADAPTER 20: sending the reset assert answer failed: -6"));
    g_sendResult = 0;
    g_reset.Set = NULL;
    m = (struct TestMessage) { 0 };
    ctt_reset_deassert_invocation(&m.Base, DEV_A, 4);
    __Expect(&m, OS_ENOTSUPPORTED, 4);
    g_reset.Set = __ResetSet;
    __StopServing();
    m = (struct TestMessage) { 0 };
    ctt_reset_assert_invocation(&m.Base, DEV_A, 3);
    __Expect(&m, OS_ENOENT, 4);
    __Unload();

    __Load(DEVICE_CONTROLLER_CLOCK);
    m = (struct TestMessage) { 0 };
    ctt_reset_assert_invocation(&m.Base, DEV_A, 3);
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    __Unload();
    printf("reset adapter: passed\n");
}

static void
TestPowerDomain(void)
{
    struct TestMessage m;

    __Load(DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET);
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_A, 1, 2);
    __Expect(&m, OS_EOK, 1);
    CHECK(g_call.First == 1 && g_call.Flag);
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_A, 1, 0);
    __Expect(&m, OS_EOK, 2);
    CHECK(!g_call.Flag);
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_UNKNOWN, 1, 1);
    __Expect(&m, OS_ENOENT, 2);
    g_sendResult = -7;
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_A, 1, 1);
    __Expect(&m, OS_EOK, 3);
    CHECK(__Logged("TEST-ADAPTER 20: sending the power domain switch answer failed: -7"));
    g_sendResult = 0;
    g_powerDomain.SetEnabled = NULL;
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_A, 1, 1);
    __Expect(&m, OS_ENOTSUPPORTED, 3);
    __StopServing();
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_A, 1, 1);
    __Expect(&m, OS_ENOENT, 3);
    __Unload();

    __Load(DEVICE_CONTROLLER_RESET);
    m = (struct TestMessage) { 0 };
    ctt_power_domain_set_enabled_invocation(&m.Base, DEV_A, 1, 1);
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    __Unload();
    printf("power domain adapter: passed\n");
}

static void
TestFirmware(void)
{
    struct TestMessage m;

    __Load(DEVICE_CONTROLLER_FIRMWARE | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK);
    // The protocols follow the kind bits: gpio, clock, firmware.
    CHECK(g_protocolCount == 4 && g_protocolIds[1] == ctt_gpio_server_protocol.id &&
          g_protocolIds[2] == ctt_clock_server_protocol.id && g_protocolIds[3] == ctt_firmware_server_protocol.id);
    g_chip.Result = OS_ETIMEOUT;
    m = (struct TestMessage) { 0 };
    ctt_firmware_stop_display_invocation(&m.Base, DEV_A);
    __Expect(&m, OS_ETIMEOUT, 1);
    CHECK(strcmp(g_call.Name, "StopDisplay") == 0);
    g_chip.Result = OS_EOK;
    m = (struct TestMessage) { 0 };
    ctt_firmware_stop_display_invocation(&m.Base, DEV_UNKNOWN);
    __Expect(&m, OS_ENOENT, 1);
    g_sendResult = -8;
    m = (struct TestMessage) { 0 };
    ctt_firmware_stop_display_invocation(&m.Base, DEV_A);
    __Expect(&m, OS_EOK, 2);
    CHECK(__Logged("TEST-ADAPTER 20: sending the display stop answer failed: -8"));
    g_sendResult = 0;
    g_firmware.StopDisplay = NULL;
    m = (struct TestMessage) { 0 };
    ctt_firmware_stop_display_invocation(&m.Base, DEV_A);
    __Expect(&m, OS_ENOTSUPPORTED, 2);
    __StopServing();
    m = (struct TestMessage) { 0 };
    ctt_firmware_stop_display_invocation(&m.Base, DEV_A);
    __Expect(&m, OS_ENOENT, 2);
    __Unload();

    __Load(DEVICE_CONTROLLER_GPIO);
    m = (struct TestMessage) { 0 };
    ctt_firmware_stop_display_invocation(&m.Base, DEV_A);
    __Expect(&m, OS_ENOTSUPPORTED, 0);
    __Unload();
    printf("firmware adapter: passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// Requests on threads of their own

struct TestJob {
    pthread_t   Thread;
    uuid_t      Device;
    volatile int Done;
    oserr_t     Result;
};

static void*
__RequestMain(
    _In_ void* argument)
{
    struct TestJob*    job = argument;
    struct TestMessage message = { 0 };

    ctt_gpio_get_value_invocation(&message.Base, job->Device, 4);
    CHECK(message.Answers == 1);
    job->Result = message.Result;
    __atomic_store_n(&job->Done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void*
__UnloadMain(
    _In_ void* argument)
{
    struct TestJob* job = argument;

    OnUnload();
    __atomic_store_n(&job->Done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void
__Start(
    _In_ struct TestJob* job,
    _In_ uuid_t          deviceId,
    _In_ void*         (*entry)(void*))
{
    job->Device = deviceId;
    job->Done = 0;
    job->Result = OS_EUNKNOWN;
    CHECK(pthread_create(&job->Thread, NULL, entry, job) == 0);
}

// How long a test waits for something that must happen. It only bounds a
// wait for an event the test has forced: a state that the code under test
// reaches unless it is wrong. A mutation that keeps the state from coming
// fails the CHECK after this time, and nothing passes because a wait was
// short. Never used to conclude that something did not happen.
#define EVENT_TIMEOUT_MS 20000U

// Waits for flag to become set, at most EVENT_TIMEOUT_MS, and answers
// whether it is.
static bool
__WaitFor(
    _In_ volatile int* flag)
{
    struct timespec step = { 0, 1000000 };

    for (uint32_t i = 0; i < EVENT_TIMEOUT_MS; i++) {
        if (__atomic_load_n(flag, __ATOMIC_SEQ_CST)) {
            return true;
        }
        nanosleep(&step, NULL);
    }
    return __atomic_load_n(flag, __ATOMIC_SEQ_CST) != 0;
}

// Waits until some thread is stuck in usched_mtx_lock on mutex, at most
// EVENT_TIMEOUT_MS. A thread counts from just before it blocks until it holds
// the lock, so while the holder keeps the lock the waiter stays counted.
static bool
__WaitForWaiter(
    _In_ struct usched_mtx* mutex)
{
    return __WaitFor(&g_mutexes[__MutexIndex(mutex)].Waiters);
}

static void
__ArmGate(
    _In_ uuid_t deviceId)
{
    pthread_mutex_lock(&g_gate.Lock);
    g_gate.Device = deviceId;
    g_gate.Entered = 0;
    g_gate.Released = 0;
    pthread_mutex_unlock(&g_gate.Lock);
}

static void
__OpenGate(void)
{
    pthread_mutex_lock(&g_gate.Lock);
    g_gate.Released = 1;
    g_gate.Device = UUID_INVALID;
    pthread_cond_broadcast(&g_gate.Changed);
    pthread_mutex_unlock(&g_gate.Lock);
}

static PlatformControllerDevice_t*
__Device(
    _In_ uuid_t deviceId)
{
    return list_find_value(&PlatformControllerModuleHost()->Devices, (void*)(uintptr_t)deviceId);
}

// Each device has its own serve lock. A request to device A runs while a
// request to device B waits inside its chip function, and a second request
// to B waits for the first, without holding up a request to A.
static void
TestDeviceLocks(void)
{
    struct TestJob first;
    struct TestJob second;
    struct TestJob other;
    uint32_t       calls;

    __Load(DEVICE_CONTROLLER_GPIO);
    __RegisterPlatform(DEV_B, g_compatibles, sizeof(g_compatibles));
    CHECK(__Device(DEV_B) != NULL);

    // B waits in its chip function until the gate opens. A request to A must
    // finish meanwhile: with one lock for all devices it could not.
    __ArmGate(DEV_B);
    __Start(&first, DEV_B, __RequestMain);
    CHECK(__WaitFor(&g_gate.Entered));
    __Start(&other, DEV_A, __RequestMain);
    CHECK(__WaitFor(&other.Done));
    CHECK(other.Result == OS_EOK && !first.Done);
    pthread_join(other.Thread, NULL);

    // A second request to B gets stuck on the ServeLock of B, which the first
    // holds while the gate is shut. Only then does a request to A start: its
    // lookup needs the list lock, so it finishes only when the stuck request
    // holds no list lock.
    calls = g_call.Calls;
    __Start(&second, DEV_B, __RequestMain);
    CHECK(__WaitForWaiter(&__Device(DEV_B)->ServeLock));
    __Start(&other, DEV_A, __RequestMain);
    CHECK(__WaitFor(&other.Done));
    CHECK(other.Result == OS_EOK && !second.Done && g_call.Calls == calls + 1);
    __OpenGate();
    pthread_join(first.Thread, NULL);
    pthread_join(second.Thread, NULL);
    pthread_join(other.Thread, NULL);
    CHECK(first.Result == OS_EOK && second.Result == OS_EOK && g_call.Calls == calls + 2);
    __Unload();
    printf("one serve lock per device: passed\n");
}

// The teardown of a device waits for its running request, and the record
// is not freed while the request still holds it.
static void
TestTeardownWaits(void)
{
    struct TestJob request;
    struct TestJob unload;

    __Load(DEVICE_CONTROLLER_GPIO);
    __RegisterPlatform(DEV_B, g_compatibles, sizeof(g_compatibles));
    __ArmGate(DEV_B);
    __Start(&request, DEV_B, __RequestMain);
    CHECK(__WaitFor(&g_gate.Entered));

    // The stop tears A down, then gets stuck on the ServeLock of B, which the
    // request holds while the gate is shut.
    __atomic_store_n(&g_usersDoneWaits, 0, __ATOMIC_SEQ_CST);
    __Start(&unload, 0, __UnloadMain);
    CHECK(__WaitForWaiter(&__Device(DEV_B)->ServeLock));
    CHECK(!unload.Done && __Device(DEV_A) == NULL && __Device(DEV_B) != NULL);

    // The request lets go of the ServeLock of B, and pauses before it
    // leaves the Users of B. The stop goes on, unlinks B and waits.
    pthread_mutex_lock(&g_pause.Lock);
    g_pause.Paused = 0;
    g_pause.Released = 0;
    pthread_mutex_unlock(&g_pause.Lock);
    g_pauseThread = request.Thread;
    __atomic_store_n(&g_pauseAfter, &__Device(DEV_B)->ServeLock, __ATOMIC_SEQ_CST);
    __OpenGate();
    CHECK(__WaitFor(&g_pause.Paused));

    // While the request stays counted in the Users of B, the stop must come
    // to wait on UsersDone, with B unlinked and not freed.
    CHECK(__WaitFor(&g_usersDoneWaits));
    CHECK(!unload.Done && __Device(DEV_B) == NULL);

    // The request leaves, and the stop frees B.
    pthread_mutex_lock(&g_pause.Lock);
    g_pause.Released = 1;
    pthread_cond_broadcast(&g_pause.Changed);
    pthread_mutex_unlock(&g_pause.Lock);
    pthread_join(request.Thread, NULL);
    pthread_join(unload.Thread, NULL);
    CHECK(request.Result == OS_EOK && unload.Done);
    CHECK(PlatformControllerModuleHost()->Devices.head == NULL);
    printf("teardown waits for a running request: passed\n");
}

// The entry points and driver contract handlers of the macro.
static void
TestModule(void)
{
    struct sys_device  description = { 0 };
    struct TestMessage m = { 0 };

    // A platform module refuses an ACPI description.
    __Load(DEVICE_CONTROLLER_GPIO);
    description.content_type = SYS_DEVICE_CONTENT_ACPI;
    description.content.acpi.id = 21;
    ctt_driver_register_device_invocation(&m.Base, &description);
    CHECK(__Logged("TEST-ADAPTER: device of content type") && __Logged("is not a platform device"));
    CHECK(list_find_value(&PlatformControllerModuleHost()->Devices, (void*)(uintptr_t)21) == NULL);

    // A compatible list without the type's compatible, a list cut short
    // and an empty list are refused.
    __RegisterPlatform(26, "test,other", sizeof("test,other"));
    __RegisterPlatform(27, "test,adapter", sizeof("test,adapter") - 1);
    __RegisterPlatform(28, NULL, 0);
    CHECK(__Device(26) == NULL && __Device(27) == NULL && __Device(28) == NULL);
    CHECK(__Logged("TEST-ADAPTER 26: the device is no TEST-ADAPTER block this driver knows"));

    // ioctl answers OS_ENOTSUPPORTED, get_device_protocols answers nothing,
    // OnEvent hands every event back.
    ctt_driver_ioctl_invocation(&m.Base, DEV_A, 1, NULL, 0);
    CHECK(m.Answers == 1 && m.Result == OS_ENOTSUPPORTED);
    g_sendResult = -9;
    m = (struct TestMessage) { 0 };
    ctt_driver_ioctl_invocation(&m.Base, DEV_A, 1, NULL, 0);
    CHECK(__Logged("TEST-ADAPTER: sending the ioctl answer failed: -9"));
    g_sendResult = 0;
    m = (struct TestMessage) { 0 };
    ctt_driver_get_device_protocols_invocation(&m.Base, DEV_A);
    CHECK(m.Answers == 0);
    CHECK(OnEvent(NULL) == OS_ENOENT);
    __Unload();
    CHECK(g_enableKinds == 0);

    // An ACPI module takes the path as the context of Describe, or "-".
    g_module.Description = PlatformControllerDescriptionAcpi;
    CHECK(OnLoad() == OS_EOK);
    memset(&description, 0, sizeof(description));
    description.content_type = SYS_DEVICE_CONTENT_ACPI;
    description.content.acpi.id = 22;
    description.content.acpi.path = "\\_SB_.GIO0";
    description.content.acpi.ids = (uint8_t*)"TEST0001\0PNP0C02";
    description.content.acpi.ids_count = sizeof("TEST0001\0PNP0C02");
    ctt_driver_register_device_invocation(&m.Base, &description);
    CHECK(__Logged("context \\_SB_.GIO0"));
    description.content.acpi.id = 23;
    description.content.acpi.path = NULL;
    description.content.acpi.ids = (uint8_t*)"PNP0C02\0TEST0001";
    description.content.acpi.ids_count = sizeof("PNP0C02\0TEST0001");
    ctt_driver_register_device_invocation(&m.Base, &description);
    CHECK(__Logged("context -"));
    CHECK(list_find_value(&PlatformControllerModuleHost()->Devices, (void*)(uintptr_t)23) != NULL);

    // The ACPI module looks for the AcpiId, not the compatible: an ACPI
    // device with the compatible as its _HID is no device of the driver.
    description.content.acpi.id = 25;
    description.content.acpi.ids = (uint8_t*)"test,adapter";
    description.content.acpi.ids_count = sizeof("test,adapter");
    ctt_driver_register_device_invocation(&m.Base, &description);
    CHECK(list_find_value(&PlatformControllerModuleHost()->Devices, (void*)(uintptr_t)25) == NULL);
    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.id = 24;
    ctt_driver_register_device_invocation(&m.Base, &description);
    CHECK(__Logged("is not an ACPI device"));
    CHECK(list_find_value(&PlatformControllerModuleHost()->Devices, (void*)(uintptr_t)24) == NULL);
    __Unload();
    g_module.Description = PlatformControllerDescriptionPlatform;

    // A driver protocol gracht refuses fails the load.
    g_driverProtocolResult = -1;
    CHECK(OnLoad() == OS_EUNKNOWN);
    g_driverProtocolResult = 0;
    printf("module entry points and driver handlers: passed\n");
}

int
main(void)
{
    TestGpio();
    TestClock();
    TestPins();
    TestReset();
    TestPowerDomain();
    TestFirmware();
    TestDeviceLocks();
    TestTeardownWaits();
    TestModule();
    printf("platform adapter tests: passed\n");
    return 0;
}
