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
 * Host test for the RP1 UART setup in deviced, on a bundled Raspberry Pi 5
 * tree: the clock block as a clock controller and the GPIO block as a GPIO
 * and pin controller, the stage requests of an RP1 child that reach them
 * through the dependency layer (bus/rp1/child-resources.c), the children
 * that wait for an owner (bus/rp1/publish.c and waiting.c), and the removal
 * of a bus whose blocks work as controllers (bus/rp1/rp1.c and runtime.c).
 * RP1 UART0 (serial@30000), its clock block, its GPIO block and the Ethernet
 * MAC become children of a modelled RP1 bus.
 *
 * Both blocks are served by a fake rp1 driver, which stands in for the
 * request layer of the controllers (dependency/controller/calls.c). It logs
 * every request in order. The register work of the real driver is tested in
 * testing/rp1_clocks_test.c and testing/rp1_gpio_pins_test.c, and the pin
 * owner of the dependency layer in testing/firmware/pins_controller_test.c.
 * deviced maps no register range here, so every mapping call fails a check.
 *
 * The cases check the requests to the driver for DevicePrepare and
 * DeviceStop, the restore after a failed request, the clock rate answer, the
 * process checks, the interrupt source rule, the refusal of firmware
 * descriptions the setup does not support, the controller requests of both
 * blocks, the release of the children that waited for them, and the end of
 * their controllers when a block or the bus goes away.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <threads.h>
static int __TestSleep(const struct timespec*, struct timespec*);
#define thrd_sleep __TestSleep
#include "../../services/deviced/firmware/tree/decode-log.c"
#include "../../services/deviced/firmware/tree/reader.c"
#include "../../services/deviced/firmware/tree/tree.c"
#include "../../services/deviced/firmware/tree/resources.c"
#include "../../services/deviced/firmware/tree/shared-tree.c"
#include "../../services/deviced/firmware/tree/node.c"
#include "../../services/deviced/firmware/bindings/board-dma.c"
#include "../../services/deviced/firmware/bindings/dependencies.c"
// The board rules of a build without board knowledge: every node keeps its
// clocks, and no range grows.
#include "../../services/deviced/firmware/boards/none.c"
#include "../../services/deviced/firmware/bindings/controllers.c"
#include "../../services/deviced/firmware/bindings/pins.c"
#include "../../services/deviced/firmware/bindings/gpio.c"
#include "../../services/deviced/core/io.c"
#include "../../services/deviced/dependency/owners.c"
#include "../../services/deviced/dependency/consumer/plan.c"
#include "../../services/deviced/dependency/consumer/prepare.c"
#include "../../services/deviced/dependency/consumer/clock.c"
#include "../../services/deviced/dependency/consumer/supply.c"
#include "../../services/deviced/dependency/consumer/requests.c"
#include "../../services/deviced/dependency/consumer/connections.c"
#include "../../services/deviced/dependency/consumer/waiting.c"
#include "../../services/deviced/dependency/controller/controller.c"
#include "../../services/deviced/dependency/controller/clock-owner.c"
#include "../../services/deviced/dependency/controller/pins-owner.c"
#include "../../services/deviced/dependency/controller/switch-owner.c"
#include "../../services/deviced/dependency/controller/reset-owner.c"
#include "../../services/deviced/dependency/controller/power-domain-owner.c"
#include "../../services/deviced/dependency/controller/i2c-owner.c"
#include "../../services/deviced/dependency/controller/gpio.c"
#include "../../services/deviced/dependency/consumer/gpio-line.c"
// No regulator owner is built here, so no line is a regulator's.
int DmRegulatorDrivesLine(uint32_t controller, uint32_t line) { (void)controller; (void)line; return 0; }
// Rp1RuntimeChildHoldsSource is the real one, so the test reaches the source
// owner check through the same code as the service.
#include "../../services/deviced/bus/rp1/runtime-source.c"
#include "../../services/deviced/bus/rp1/child-resources.c"
// The request gate of the bus is watched by the test (__TestRequestBegin),
// so a fake driver can tell that a request runs.
static oserr_t __TestRequestBegin(struct DmDependencyConsumer*, struct usched_mtx*, struct usched_cnd*,
                                  DmConsumerBusCheckFn, void*);
static void __TestRequestEnd(struct DmDependencyConsumer*, struct usched_mtx*, struct usched_cnd*);
#define DmConsumerRequestBegin __TestRequestBegin
#define DmConsumerRequestEnd __TestRequestEnd
#include "../../services/deviced/bus/rp1/child.c"
#undef DmConsumerRequestBegin
#undef DmConsumerRequestEnd
#include "../../services/deviced/bus/rp1/publish.c"
#include "../../services/deviced/bus/rp1/waiting.c"
#include "../../services/deviced/bus/rp1/runtime.c"
#include "../../services/deviced/bus/rp1/rp1.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The requests of children that run now, innermost last. A request of
// another child may run inside the driver call of the first one.
static struct DmDependencyConsumer* g_runningRequests[4];
static unsigned int                 g_runningRequestCount;
// The child whose driver is being cleaned up (DmConsumerDriverLost), or NULL. The
// dependency layer marks it busy itself, unseen by __TestRequestBegin.
static struct DmDependencyConsumer* g_lostConsumer;
// Run once by the next driver call, as another job (__TestRequestGate).
static void                       (*g_duringDriverCall)(void);

static oserr_t
__TestRequestBegin(
    struct DmDependencyConsumer* consumer,
    struct usched_mtx*           busLock,
    struct usched_cnd*           busIdle,
    DmConsumerBusCheckFn         checkBus,
    void*                        context)
{
    oserr_t status = DmConsumerRequestBegin(consumer, busLock, busIdle, checkBus, context);

    if (status == OS_EOK) {
        CHECK(g_runningRequestCount < 4 && DmConsumerIsBusy(consumer));
        g_runningRequests[g_runningRequestCount++] = consumer;
    }
    return status;
}

static void
__TestRequestEnd(
    struct DmDependencyConsumer* consumer,
    struct usched_mtx*           busLock,
    struct usched_cnd*           busIdle)
{
    CHECK(g_runningRequestCount != 0 && g_runningRequests[g_runningRequestCount - 1] == consumer);
    g_runningRequestCount--;
    DmConsumerRequestEnd(consumer, busLock, busIdle);
    CHECK(!DmConsumerIsBusy(consumer));
}

// A driver call that a child request makes runs with that child busy and
// without the bus lock. Calls outside a request (the test's own releases)
// are not checked.
static void
__CheckDriverCallLocks(struct DmController* controller);

// Process IDs of the driver and of another process.
#define DRIVER 1
#define OTHER  2

// The clocks a UART names: clk_uart, then the phase output of the SYS PLL.
// The Ethernet MAC names clk_sys twice, clk_eth_tsu and clk_eth.
#define CLOCK_SYS_PHASE 6U
#define CLOCK_SYS       12U
#define CLOCK_UART      15U
#define CLOCK_ETH       16U
#define CLOCK_ETH_TSU   29U
#define UART_RATE       50000000U
#define PHASE_RATE      100000000U

// The lines of the RP1 GPIO block.
#define GPIO_LINES 54U

// The driver endpoint of the fake rp1 driver.
#define FAKE_DRIVER_HANDLE 77

// The locks of this test: the dependency lock, the operation lock of each
// controller record and the lock of each RP1 bus. The test runs on one
// thread. The lock calls check the lock order of dependency/owners.h: a bus
// lock or an operation lock first, never both, then the dependency lock, and
// nothing taken while the dependency lock is held. The locks of a job that
// __RunAsOtherJob set aside may not be taken by the other job, which would
// wait for them forever.
static int                g_dependencyLockHeld;
static unsigned int       g_busLocks;
static struct usched_mtx* g_operationLocks[4];
static unsigned int       g_operationLockCount;
static int                g_setAsideDependencyLock;
static unsigned int       g_setAsideBusLocks;
static struct usched_mtx* g_setAsideOperationLocks[4];
static unsigned int       g_setAsideOperationLockCount;

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }

// Tells whether a lock is the operation lock of a controller record.
static int
__IsOperationLock(
    _In_ const struct usched_mtx* mutex)
{
    for (struct DmController* controller = DmControllerNext(NULL); controller != NULL;
         controller = DmControllerNext(controller)) {
        if (&controller->OperationLock == mutex) {
            return 1;
        }
    }
    return 0;
}

static int
__OperationLockHeld(
    _In_ const struct usched_mtx* mutex,
    _In_ struct usched_mtx* const* locks,
    _In_ unsigned int              count)
{
    for (unsigned int i = 0; i < count; i++) {
        if (locks[i] == mutex) {
            return 1;
        }
    }
    return 0;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    if (mutex == &g_dependencyLock) {
        CHECK(!g_dependencyLockHeld && !g_setAsideDependencyLock);
        g_dependencyLockHeld = 1;
        return;
    }
    if (__IsOperationLock(mutex)) {
        CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_operationLockCount < 4);
        CHECK(!__OperationLockHeld(mutex, g_operationLocks, g_operationLockCount));
        CHECK(!__OperationLockHeld(mutex, g_setAsideOperationLocks, g_setAsideOperationLockCount));
        g_operationLocks[g_operationLockCount++] = mutex;
        return;
    }
    CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_setAsideBusLocks == 0 && g_operationLockCount == 0);
    g_busLocks++;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    if (mutex == &g_dependencyLock) {
        CHECK(g_dependencyLockHeld);
        g_dependencyLockHeld = 0;
        return;
    }
    if (g_operationLockCount != 0 && g_operationLocks[g_operationLockCount - 1] == mutex) {
        g_operationLockCount--;
        return;
    }
    CHECK(g_busLocks == 1);
    g_busLocks--;
}

// The device whose driver holds a DMA lease, or UUID_INVALID. The real count is in
// the registry (core/dma-device.c), which device_provider_test.c covers.
static uuid_t g_dmaLeaseDevice = UUID_INVALID;

int
DmDeviceDmaInUse(
    _In_ uuid_t deviceId)
{
    // The registry lock may follow a bus lock, but no caller holds the
    // dependency lock or an operation lock here.
    CHECK(!g_dependencyLockHeld && g_operationLockCount == 0);
    return deviceId != UUID_INVALID && deviceId == g_dmaLeaseDevice;
}

// A request to a controller driver runs with that controller's operation
// lock held, and without the dependency lock and any bus lock. A call from
// a child request runs with that child busy.
static void
__CheckDriverCallLocks(
    _In_ struct DmController* controller)
{
    CHECK(!g_dependencyLockHeld && g_busLocks == 0);
    CHECK(__OperationLockHeld(&controller->OperationLock, g_operationLocks, g_operationLockCount));
    if (g_runningRequestCount != 0) {
        CHECK(DmConsumerIsBusy(g_runningRequests[g_runningRequestCount - 1]));
    }
    if (g_lostConsumer != NULL) {
        CHECK(DmConsumerIsBusy(g_lostConsumer));
    }
}

// Runs work as another job of the scheduler would: with no lock held, while
// the locks of the current job stay held. The test runs on one thread, so
// this is how a second request runs while the first one waits.
static void
__RunAsOtherJob(
    _In_ void (*work)(void))
{
    int          dependencyLock = g_dependencyLockHeld;
    unsigned int busLocks = g_busLocks;
    unsigned int operationLocks = g_operationLockCount;

    CHECK(!g_setAsideDependencyLock && g_setAsideBusLocks == 0 && g_setAsideOperationLockCount == 0);
    g_setAsideDependencyLock = dependencyLock;
    g_setAsideBusLocks = busLocks;
    memcpy(g_setAsideOperationLocks, g_operationLocks, sizeof(g_operationLocks));
    g_setAsideOperationLockCount = operationLocks;
    g_dependencyLockHeld = 0;
    g_busLocks = 0;
    g_operationLockCount = 0;
    work();
    CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_operationLockCount == 0);
    g_setAsideDependencyLock = 0;
    g_setAsideBusLocks = 0;
    g_setAsideOperationLockCount = 0;
    memcpy(g_operationLocks, g_setAsideOperationLocks, sizeof(g_operationLocks));
    g_dependencyLockHeld = dependencyLock;
    g_busLocks = busLocks;
    g_operationLockCount = operationLocks;
}

// The bus condition of the request gate. A request that finds its child busy
// would sleep until the request that runs marks the child idle. Here
// usched_cnd_wait runs the end of that other request, as another job: the
// test sets g_onIdleWait to a function that ends it, and the wait checks that
// it woke the waiting request. A wait that nothing would ever end fails.
static unsigned int g_idleWaits;
static unsigned int g_idleWakeups;
static void       (*g_onIdleWait)(void);

void usched_cnd_init(struct usched_cnd* condition) { memset(condition, 0, sizeof(*condition)); }

void
usched_cnd_wait(
    _In_ struct usched_cnd* condition,
    _In_ struct usched_mtx* mutex)
{
    void       (*otherRequest)(void) = g_onIdleWait;
    unsigned int wakeups = g_idleWakeups;

    (void)condition;
    CHECK(mutex != &g_dependencyLock && g_busLocks == 1 && !g_dependencyLockHeld);
    CHECK(otherRequest != NULL);
    g_idleWaits++;
    g_onIdleWait = NULL;
    usched_mtx_unlock(mutex);
    __RunAsOtherJob(otherRequest);
    usched_mtx_lock(mutex);
    CHECK(g_idleWakeups != wakeups);
}

void
usched_cnd_notify_all(
    _In_ struct usched_cnd* condition)
{
    (void)condition;
    CHECK(g_busLocks == 1);
    g_idleWakeups++;
}

// Set RP1_SERIAL_TEST_LOG in the environment to see deviced's log lines.
// g_errorLines counts the error lines, so a case can tell that a failure was
// logged. g_waitsLines counts the NOTICE lines that say what a child waits
// for, and g_releaseLine keeps the last line about a released child.
static unsigned int g_errorLines;
static unsigned int g_waitsLines;
static char         g_releaseLine[128];

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorLines++;
    }
    if (strstr(format, "waits for") != NULL) {
        // The child is marked under the bus lock, and its owners are asked
        // under the dependency lock.
        CHECK(level == OSSYSLOGLEVEL_TRACE && g_busLocks == 1 && g_dependencyLockHeld);
        g_waitsLines++;
    }
    if (strstr(format, "has every dependency owner") != NULL) {
        va_start(arguments, format);
        vsnprintf(g_releaseLine, sizeof(g_releaseLine), format, arguments);
        va_end(arguments);
    }
    if (getenv("RP1_SERIAL_TEST_LOG") == NULL) {
        return;
    }
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
}

// deviced maps no register of RP1 any more. The rp1 driver maps the clock and
// GPIO blocks itself.
oserr_t
DeviceIoCreateMemory(
    _Out_ DeviceIo_t* io,
    _In_  uintptr_t   base,
    _In_  size_t      length)
{
    (void)io;
    (void)base;
    (void)length;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

oserr_t DeviceIoRelease(DeviceIo_t* io) { (void)io; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceIoDestroy(DeviceIo_t* io) { (void)io; CHECK(0); return OS_ENOTSUPPORTED; }

// The interrupt sources of the runtime are not started here.
size_t
DeviceIoRead(DeviceIo_t* io, size_t offset, size_t width)
{
    (void)io; (void)offset; (void)width; CHECK(0); return 0;
}
oserr_t
DeviceIoWrite(DeviceIo_t* io, size_t offset, size_t value, size_t width)
{
    (void)io; (void)offset; (void)value; (void)width; CHECK(0); return OS_ENOTSUPPORTED;
}

// The PHY reset of the MAC is tested in ethernet_test.c. No case here waits.
static int
__TestSleep(
    _In_  const struct timespec* interval,
    _Out_ struct timespec*       remaining)
{
    (void)interval;
    (void)remaining;
    CHECK(0);
    return 0;
}

/******************************************************************************
 * The fake rp1 driver.
 *****************************************************************************/

/**
 * @brief One request the fake rp1 driver got, in the order of arrival. Line
 * is the clock for the two clock kinds and the GPIO line for the others.
 * Value is the level of a GPIO request or the bias of an apply.
 */
enum __CallKind {
    CallClockStart,
    CallClockStop,
    CallApply,
    CallRestore
};

struct __Call {
    enum __CallKind Kind;
    uint32_t        Line;
    uint32_t        Value;
    char            Function[16];
};

#define CALL_LOG_SIZE 64

// The fake rp1 driver behind the controllers of the clock block and of the
// GPIO block. It stands in for the request layer
// (dependency/controller/calls.c) and keeps its rules: a request for an ended
// controller is refused with OS_ENOTCONNECTED and is not sent, and a request
// to a driver that is gone ends the controller.
// Clock part: Running is the state of each clock as the driver reports it.
// The read-only clocks 6 and 12 run from the start. GetEnabledStatus,
// StartStatus and RateStatus are the driver's answer for one clock, OS_EOK
// unless a case fails it. Requests counts the clock requests.
// Pin part: Applied tells which lines have a pin setting applied, with the
// function and bias of the last apply. FailApply and FailRestore name the
// apply or restore request, counted from 1 across the case, that answers
// FailStatus instead. PinRequests counts the pin requests. ClockGone and
// GpioGone make the driver gone for the requests of one block.
static struct {
    int           Running[32];
    uint64_t      Rates[32];
    oserr_t       GetEnabledStatus[32];
    oserr_t       StartStatus[32];
    oserr_t       RateStatus[32];
    int           ClockGone;
    unsigned int  Requests;
    unsigned int  GetEnabled[32];
    unsigned int  Starts[32];
    unsigned int  Stops[32];
    unsigned int  RateReads[32];

    int           Applied[GPIO_LINES];
    char          Functions[GPIO_LINES][16];
    uint32_t      Biases[GPIO_LINES];
    unsigned int  Applies;
    unsigned int  Restores;
    unsigned int  FailApply;
    unsigned int  FailRestore;
    oserr_t       FailStatus;
    int           GpioGone;
    unsigned int  PinRequests;

    struct __Call Calls[CALL_LOG_SIZE];
    unsigned int  CallCount;
} g_driver;

// The device IDs of the clock block and of the GPIO block, which the
// controllers send their requests for, and the ones DmDeviceGetDriver knows
// the driver of.
static uuid_t g_clockDeviceId;
static uuid_t g_gpioDeviceId;

static void
__DriverReset(void)
{
    memset(&g_driver, 0, sizeof(g_driver));
    g_driver.Running[CLOCK_SYS_PHASE] = 1;
    g_driver.Running[CLOCK_SYS] = 1;
    g_driver.Rates[CLOCK_SYS_PHASE] = PHASE_RATE;
    g_driver.Rates[CLOCK_SYS] = 200000000U;
    g_driver.Rates[CLOCK_UART] = UART_RATE;
    g_driver.Rates[CLOCK_ETH] = 125000000U;
    g_driver.Rates[CLOCK_ETH_TSU] = 50000000U;
}

// Forgets the logged requests and the failures a case asked for. The state
// of the clocks and pins stays.
static void
__DriverClearLog(void)
{
    g_driver.CallCount = 0;
    g_driver.Applies = 0;
    g_driver.Restores = 0;
    g_driver.FailApply = 0;
    g_driver.FailRestore = 0;
    g_driver.FailStatus = OS_EOK;
}

static void
__DriverLog(
    _In_ enum __CallKind kind,
    _In_ uint32_t        line,
    _In_ uint32_t        value,
    _In_ const char*     function)
{
    struct __Call* call;

    CHECK(g_driver.CallCount < CALL_LOG_SIZE);
    call = &g_driver.Calls[g_driver.CallCount++];
    call->Kind = kind;
    call->Line = line;
    call->Value = value;
    snprintf(call->Function, sizeof(call->Function), "%s", function != NULL ? function : "");
}

// Tells whether request index of the log is the given one.
static int
__Logged(
    _In_ unsigned int    index,
    _In_ enum __CallKind kind,
    _In_ uint32_t        line)
{
    return index < g_driver.CallCount && g_driver.Calls[index].Kind == kind && g_driver.Calls[index].Line == line;
}

// Sends one request to the fake driver, with the rules of calls.c. Returns
// OS_EOK when the driver handles the request. device is the device the
// request belongs to, the clock block or the GPIO block.
static oserr_t
__DriverSend(
    _In_ struct DmController* controller,
    _In_ uuid_t               device,
    _In_ int                  gone)
{
    void (*duringCall)(void) = g_duringDriverCall;

    // Every request to a controller driver is made with the controller's
    // operation lock held, and without the dependency lock and a bus lock. A
    // child request makes it with its child busy.
    __CheckDriverCallLocks(controller);
    if (duringCall != NULL) {
        g_duringDriverCall = NULL;
        __RunAsOtherJob(duringCall);
    }
    if (controller->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }

    CHECK(controller->Target.DriverHandle == FAKE_DRIVER_HANDLE);
    CHECK(controller->Target.DeviceId == device);
    if (gone) {
        return DmControllerEndIfDriverLost(controller, OS_ECONNABORTED);
    }
    return OS_EOK;
}

static oserr_t
__ClockSend(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock)
{
    CHECK(clock < 32);
    if (controller->State == DmControllerWorking) {
        g_driver.Requests++;
    }
    return __DriverSend(controller, g_clockDeviceId, g_driver.ClockGone);
}

oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled)
{
    oserr_t status = __ClockSend(controller, clock);

    if (status != OS_EOK) {
        return status;
    }
    g_driver.GetEnabled[clock]++;
    if (g_driver.GetEnabledStatus[clock] != OS_EOK) {
        return g_driver.GetEnabledStatus[clock];
    }
    *enabled = g_driver.Running[clock];
    return OS_EOK;
}

oserr_t
DmControllerClockSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock,
    _In_ int                  enabled)
{
    oserr_t status = __ClockSend(controller, clock);

    if (status != OS_EOK) {
        return status;
    }

    if (!enabled) {
        g_driver.Stops[clock]++;
        g_driver.Running[clock] = 0;
        __DriverLog(CallClockStop, clock, 0, NULL);
        return OS_EOK;
    }

    g_driver.Starts[clock]++;
    __DriverLog(CallClockStart, clock, 0, NULL);
    if (g_driver.StartStatus[clock] != OS_EOK) {
        return g_driver.StartStatus[clock];
    }
    g_driver.Running[clock] = 1;
    return OS_EOK;
}

oserr_t
DmControllerClockGetRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ uint64_t*            rate)
{
    oserr_t status = __ClockSend(controller, clock);

    if (status != OS_EOK) {
        return status;
    }
    g_driver.RateReads[clock]++;
    if (g_driver.RateStatus[clock] != OS_EOK) {
        return g_driver.RateStatus[clock];
    }
    *rate = g_driver.Running[clock] ? g_driver.Rates[clock] : 0;
    return OS_EOK;
}

// The RP1 bus has no minimum rate request.
oserr_t
DmControllerClockSetMinRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _In_  uint64_t             minimum,
    _Out_ uint64_t*            rate)
{
    (void)controller;
    (void)clock;
    (void)minimum;
    (void)rate;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// The RP1 bus allows no reset controller, so no reset request is ever sent.
oserr_t
DmControllerResetAssert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    (void)controller;
    (void)line;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

oserr_t
DmControllerResetDeassert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    (void)controller;
    (void)line;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// The RP1 bus allows no power domain controller either.
oserr_t
DmControllerPowerDomainSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             domain,
    _In_ int                  enabled)
{
    (void)controller;
    (void)domain;
    (void)enabled;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// Reads the line of a pin name, "gpio" followed by its number. deviced
// passes the names of the tree unchanged.
static uint32_t
__PinLine(
    _In_ const char* pin)
{
    unsigned int line;
    char         rest;

    CHECK(sscanf(pin, "gpio%u%c", &line, &rest) == 1 && line < GPIO_LINES);
    return line;
}

static oserr_t
__PinSend(
    _In_ struct DmController* controller)
{
    if (controller->State == DmControllerWorking) {
        g_driver.PinRequests++;
    }
    return __DriverSend(controller, g_gpioDeviceId, g_driver.GpioGone);
}

oserr_t
DmControllerPinsApply(
    _In_ struct DmController* controller,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ uint32_t             bias)
{
    uint32_t line = __PinLine(pin);
    oserr_t  status = __PinSend(controller);

    if (status != OS_EOK) {
        return status;
    }

    __DriverLog(CallApply, line, bias, function);
    if (++g_driver.Applies == g_driver.FailApply) {
        return g_driver.FailStatus;
    }

    // The pin contract refuses a pin that is applied already.
    if (g_driver.Applied[line]) {
        return OS_EBUSY;
    }
    g_driver.Applied[line] = 1;
    g_driver.Biases[line] = bias;
    snprintf(g_driver.Functions[line], sizeof(g_driver.Functions[line]), "%s", function);
    return OS_EOK;
}

oserr_t
DmControllerPinsRestore(
    _In_ struct DmController* controller,
    _In_ const char*          pin)
{
    uint32_t line = __PinLine(pin);
    oserr_t  status = __PinSend(controller);

    if (status != OS_EOK) {
        return status;
    }

    __DriverLog(CallRestore, line, 0, NULL);
    if (++g_driver.Restores == g_driver.FailRestore) {
        return g_driver.FailStatus;
    }

    if (!g_driver.Applied[line]) {
        return OS_ENOENT;
    }
    g_driver.Applied[line] = 0;
    return OS_EOK;
}

// The lines of the GPIO block that a driver set with a GPIO line request
// (__TestGpioLine). The requests of the PHY reset are tested in
// ethernet_test.c. No case here asks for an ACPI interrupt route.
static uint32_t     g_gpioLevels[64];
static uint32_t     g_gpioOutputs[64];
static unsigned int g_gpioCalls;

// A line request reaches the driver with only the operation lock of the
// GPIO block held.
static void
__GpioCall(uint32_t line)
{
    CHECK(line < 64 && g_operationLockCount == 1 && !g_dependencyLockHeld && g_busLocks == 0);
    g_gpioCalls++;
}

oserr_t
DmControllerGpioSetDirection(struct DmController* controller, uint32_t line, uint32_t direction, uint32_t value)
{
    (void)controller;
    __GpioCall(line);
    g_gpioOutputs[line] = direction == DM_GPIO_OUTPUT;
    g_gpioLevels[line] = value;
    return OS_EOK;
}
oserr_t
DmControllerGpioSetValue(struct DmController* controller, uint32_t line, uint32_t value)
{
    (void)controller;
    __GpioCall(line);
    g_gpioLevels[line] = value;
    return OS_EOK;
}
oserr_t
DmControllerGpioGetValue(struct DmController* controller, uint32_t line, uint32_t* value)
{
    (void)controller;
    __GpioCall(line);
    *value = g_gpioLevels[line];
    return OS_EOK;
}
oserr_t
DmControllerGpioInterruptRoute(struct DmController* controller, uint32_t pin, uint32_t flags, uint32_t* kind,
    uint32_t* resourceIndex)
{
    (void)controller; (void)pin; (void)flags; (void)kind; (void)resourceIndex; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerGpioInterruptConnect(struct DmController* controller, uint32_t pin, uint32_t flags, uint32_t line)
{
    (void)controller; (void)pin; (void)flags; (void)line; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerGpioInterruptDisconnect(struct DmController* controller, uint32_t pin)
{
    (void)controller; (void)pin; CHECK(0); return OS_ENOTSUPPORTED;
}

// No RP1 block is the way to the platform firmware.
struct DmController* DmFirmwareFindController(void) { return NULL; }

// The registry knows the fake rp1 driver as the driver of the clock block
// and of the GPIO block. deviced asks from the enable request, with the
// dependency lock held and the bus lock free.
oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    CHECK(g_dependencyLockHeld && g_busLocks == 0);
    if ((deviceId != g_clockDeviceId && deviceId != g_gpioDeviceId) || principal != DRIVER) {
        return OS_EPERMISSIONS;
    }
    *driverHandle = FAKE_DRIVER_HANDLE;
    return OS_EOK;
}

// The manifest of the rp1 driver has no controller keys.
oserr_t
DmDriverControllerManifest(
    _In_  uuid_t                           driverHandle,
    _Out_ struct DriverControllerManifest* manifest)
{
    CHECK(g_dependencyLockHeld && g_busLocks == 0);
    CHECK(driverHandle == FAKE_DRIVER_HANDLE);
    memset(manifest, 0, sizeof(*manifest));
    return OS_EOK;
}

/******************************************************************************
 * The publication of the children, the jobs and driver binding.
 *****************************************************************************/

// Children the fake publication group took, by device ID, with whether the
// group may bind each of them.
#define PUBLISHED_MAX 16
static struct {
    uuid_t DeviceId;
    int    BindingAllowed;
} g_published[PUBLISHED_MAX];
static unsigned int g_publishedCount;
static uuid_t       g_nextDeviceId = 100;

// Called for every child on its way to the registry, before it has an ID.
// Set by the case that registers owners in that moment.
static void (*g_publishHook)(struct Rp1Child* child);

oserr_t
DmPublicationAddCopy(
    _InOut_ struct DmPublicationGroup*    group,
    _In_    const DmDeviceRegistration_t* registration,
    _In_    const char*                   name,
    _In_    int                           allowBinding,
    _InOut_ uuid_t*                       deviceId)
{
    (void)group;
    (void)name;
    // Publication takes the registry lock, which no bus lock may be held for.
    CHECK(!g_dependencyLockHeld && g_busLocks == 0);
    CHECK(registration->Bus.Operations == &g_rp1ChildBusOperations && *deviceId == UUID_INVALID);
    CHECK(g_publishedCount < PUBLISHED_MAX);
    if (g_publishHook != NULL) {
        g_publishHook(registration->Bus.Context);
    }
    *deviceId = g_nextDeviceId++;
    g_published[g_publishedCount].DeviceId = *deviceId;
    g_published[g_publishedCount].BindingAllowed = allowBinding;
    g_publishedCount++;
    return OS_EOK;
}

oserr_t
DmPublicationAllowBinding(
    _InOut_ struct DmPublicationGroup* group,
    _In_    uuid_t                     deviceId)
{
    (void)group;
    for (unsigned int i = 0; i < g_publishedCount; i++) {
        if (g_published[i].DeviceId == deviceId) {
            g_published[i].BindingAllowed = 1;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

static int
__BindingAllowed(
    _In_ uuid_t deviceId)
{
    for (unsigned int i = 0; i < g_publishedCount; i++) {
        if (g_published[i].DeviceId == deviceId) {
            return g_published[i].BindingAllowed;
        }
    }
    CHECK(0);
    return 0;
}

// Queued jobs run only when a case calls __RunJobs.
#define JOBS_MAX 8
static struct {
    usched_task_fn Entry;
    void*          Argument;
} g_jobs[JOBS_MAX];
static unsigned int g_jobCount;
static int          g_jobsFail;

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    if (g_jobsFail) {
        return UUID_INVALID;
    }
    CHECK(g_jobCount < JOBS_MAX);
    g_jobs[g_jobCount].Entry = entry;
    g_jobs[g_jobCount].Argument = argument;
    return ++g_jobCount;
}

static void
__RunJobs(void)
{
    unsigned int count = g_jobCount;

    g_jobCount = 0;
    for (unsigned int i = 0; i < count; i++) {
        g_jobs[i].Entry(g_jobs[i].Argument, NULL);
    }
}

// Devices whose driver binding was enabled, in order.
static uuid_t       g_bound[JOBS_MAX];
static unsigned int g_boundCount;

oserr_t
DmDeviceEnableDriverBinding(
    _In_ uuid_t deviceId)
{
    // Binding takes the DMA and registry locks and may start the driver, so
    // it runs from a job that holds no lock, never inside a request.
    CHECK(!g_dependencyLockHeld && g_busLocks == 0);
    CHECK(g_boundCount < JOBS_MAX);
    g_bound[g_boundCount++] = deviceId;
    return OS_EOK;
}

/******************************************************************************
 * The parts of the PCI function, the RP1 runtime and the interrupt requests
 * that the cases do not reach. The runtime of every modelled bus is stopped,
 * no child asks for DMA or an interrupt, and the PCI handler table of rp1.c
 * is never called. The sanitizers keep that table, so its functions need
 * their parts at link time.
 *****************************************************************************/

oserr_t PciDeviceAddReference(PciDevice_t* device) { (void)device; CHECK(0); return OS_ENOTSUPPORTED; }
void PciDeviceRelease(PciDevice_t* device) { (void)device; }
// Set by __TestRequestGate, so a DMA preparation can read a route.
static int g_dmaRoutesAllowed;
uuid_t PciHostGetRootDeviceId(const PciHost_t* host) { (void)host; CHECK(g_dmaRoutesAllowed); return 9; }
uuid_t PciHostGetInterruptControllerId(const PciHost_t* host) { (void)host; CHECK(0); return UUID_INVALID; }
const struct PciHostIdentification* PciHostGetIdentification(const PciHost_t* host)
{ (void)host; CHECK(0); return NULL; }
oserr_t Rp1GetDmaDescription(const struct PciDevice* parent, uint32_t childNode, struct PciDmaDescription* description)
{
    (void)parent; (void)childNode;
    CHECK(g_dmaRoutesAllowed);
    memset(description, 0, sizeof(*description));
    description->Host.HostId = 3;
    description->CachePolicy = DmDmaCacheCoherent;
    return OS_EOK;
}
// Only the attachment of an RP1 function asks for these two. The cases build
// their buses without it.
oserr_t PciHostGetDmaDescription(PciHost_t* host, struct PciDmaDescription* description)
{ (void)host; (void)description; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t FdtComposeRp1Dma(const struct FdtPciHost* host, uint32_t childNode, const FdtDmaMap_t* parent, FdtDmaMap_t* map)
{ (void)host; (void)childNode; (void)parent; (void)map; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t FdtEnumerateRp1Children(const struct FdtPciHost* host, const struct FdtRp1Range* ranges,
    uint32_t rangeCount, FdtRp1DeviceFn callback, void* context)
{ (void)host; (void)ranges; (void)rangeCount; (void)callback; (void)context; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1PciMessagesStart(struct Rp1Runtime* runtime) { (void)runtime; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1PciMessagesQuiesce(struct Rp1Runtime* runtime) { (void)runtime; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1PciMessagesStop(struct Rp1Runtime* runtime) { (void)runtime; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1CompletionStart(struct Rp1Runtime* runtime, unsigned int source)
{ (void)runtime; (void)source; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1CompletionsStop(struct Rp1Runtime* runtime) { (void)runtime; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1InterruptInitialize(struct Rp1InterruptController* controller, DeviceIo_t* registers,
    const struct Rp1InterruptParent* parent)
{ (void)controller; (void)registers; (void)parent; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1InterruptConfigure(struct Rp1InterruptController* controller, unsigned int source, unsigned int type)
{ (void)controller; (void)source; (void)type; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1InterruptEnable(struct Rp1InterruptController* controller, unsigned int source)
{ (void)controller; (void)source; CHECK(0); return OS_ENOTSUPPORTED; }
// The release of an interrupt source after its driver ended
// (__TestDriverLost). Only that case links a runtime with reserved sources.
// It stops delivery of the source in the RP1 and closes the kernel
// attachment, both under the bus lock. Closes holds the answers of the next
// closes, in order.
static struct {
    int          Allowed;
    unsigned int Disables;
    unsigned int Closes;
    oserr_t      Answers[4];
    uuid_t       Allocations[4];
} g_sourceRelease;

oserr_t Rp1InterruptDisable(struct Rp1InterruptController* controller, unsigned int source)
{
    (void)controller;
    CHECK(g_sourceRelease.Allowed && (source == 25 || source == 26));
    CHECK(g_busLocks == 1 && !g_dependencyLockHeld && g_operationLockCount == 0);
    g_sourceRelease.Disables++;
    return OS_EOK;
}
oserr_t Rp1InterruptDestroy(struct Rp1InterruptController* controller) { (void)controller; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusAttach(const InterruptBusAttachRequest_t* request)
{ (void)request; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusStatus(uuid_t handle, uuid_t principal, uuid_t device)
{ (void)handle; (void)principal; (void)device; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusClose(uuid_t handle, uuid_t principal, uuid_t device)
{
    CHECK(g_sourceRelease.Allowed && g_sourceRelease.Closes < 4);
    CHECK(principal == DRIVER && device == 30);
    CHECK(g_busLocks == 1 && !g_dependencyLockHeld && g_operationLockCount == 0);
    g_sourceRelease.Allocations[g_sourceRelease.Closes] = handle;
    return g_sourceRelease.Answers[g_sourceRelease.Closes++];
}
SCTYPE syscall1(SCTYPE function, SCTYPE argument)
{ (void)function; (void)argument; CHECK(0); return 0; }
SCTYPE syscall2(SCTYPE function, SCTYPE first, SCTYPE second)
{ (void)function; (void)first; (void)second; CHECK(0); return 0; }


/******************************************************************************
 * The modelled bus.
 *****************************************************************************/

/** @brief Inventory nodes of the UART setup in the bundled tree. */
struct __SerialNodes {
    struct FdtTree*            Tree;
    const struct FdtResources* Uart;
    const struct FdtResources* SecondUart;
    const struct FdtResources* Clock;
    const struct FdtResources* Gpio;
    const struct FdtResources* Mac;
    const struct FdtResources* Usb;
    const struct FdtResources* SecondUsb;
    const struct FdtResources* Pins;
    const struct FdtResources* FlowPins;
};

static void
__Find(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __SerialNodes*      found = context;
    const struct FdtResources* node = FdtTreeNode(found->Tree, nodes[depth].NodeOffset);

    if (FdtCompatible(&node->View, "arm,pl011-axi") && !strcmp(node->Name, "serial@30000")) {
        found->Uart = node;
    }
    if (FdtCompatible(&node->View, "arm,pl011-axi") && !strcmp(node->Name, "serial@34000")) {
        found->SecondUart = node;
    }
    if (FdtCompatible(&node->View, "raspberrypi,rp1-clocks")) {
        found->Clock = node;
    }
    if (FdtCompatible(&node->View, "raspberrypi,rp1-gpio")) {
        found->Gpio = node;
    }
    if (FdtCompatible(&node->View, "raspberrypi,rp1-gem")) {
        found->Mac = node;
    }
    if (FdtCompatible(&node->View, "snps,dwc3") && !strcmp(node->Name, "usb@200000")) {
        found->Usb = node;
    }
    if (FdtCompatible(&node->View, "snps,dwc3") && !strcmp(node->Name, "usb@300000")) {
        found->SecondUsb = node;
    }
    if (!strcmp(node->Name, "rp1_uart0_14_15")) {
        found->Pins = node;
    }
    if (!strcmp(node->Name, "rp1_uart0_ctsrts_16_17")) {
        found->FlowPins = node;
    }
}

static void
__SetProperty(
    _InOut_ struct FdtResources* node,
    _InOut_ struct FdtProperty*  properties,
    _In_    const char*          name,
    _In_    const void*          value,
    _In_    uint32_t             length)
{
    size_t i;

    for (i = 0; i < node->View.PropertyCount; i++) {
        if (!strcmp(properties[i].Name, name)) {
            break;
        }
    }
    CHECK(i < 32);
    properties[i] = (struct FdtProperty) { name, value, length };
    if (i == node->View.PropertyCount) {
        node->View.PropertyCount++;
    }
    node->View.Properties = properties;
}

// A modelled RP1 with the four children the UART setup and the waiting
// cases use. The runtime is not started, so no child holds an interrupt
// unless a case links Runtime.
struct __Bus {
    struct FdtPciHost Host;
    PciNativeHeader_t Header;
    struct PciDevice  Parent;
    struct Rp1Bus     Bus;
    struct Rp1Child   Uart;
    struct Rp1Child   Clock;
    struct Rp1Child   Gpio;
    struct Rp1Child   Mac;
    struct Rp1Runtime Runtime;
};

static void
__SetFirmware(
    _Out_ struct Rp1Child*           child,
    _In_  const struct FdtResources* node)
{
    child->Firmware.NodeOffset = node->NodeOffset;
    child->Firmware.Name = node->Name;
    child->Firmware.Compatible = (const char*)node->Compatible;
    child->Firmware.CompatibleLength = node->CompatibleLength;
}

static void
__BuildBus(
    _Out_ struct __Bus*         bus,
    _In_  struct __SerialNodes* nodes)
{
    memset(bus, 0, sizeof(*bus));
    bus->Host.Tree = nodes->Tree;
    bus->Parent.Header = &bus->Header;
    bus->Parent.DeviceId = 5;
    bus->Bus = (struct Rp1Bus) {
        .Host = &bus->Host, .Parent = &bus->Parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0
    };
    bus->Runtime.Bus = &bus->Bus;
    bus->Bus.Children = &bus->Uart;
    bus->Uart.Next = &bus->Clock;
    bus->Clock.Next = &bus->Gpio;
    bus->Gpio.Next = &bus->Mac;
    bus->Uart.Bus = bus->Clock.Bus = bus->Gpio.Bus = bus->Mac.Bus = &bus->Bus;
    bus->Uart.DeviceId = 30;
    bus->Clock.DeviceId = 18;
    bus->Gpio.DeviceId = 13;
    bus->Mac.DeviceId = 10;
    __SetFirmware(&bus->Uart, nodes->Uart);
    __SetFirmware(&bus->Clock, nodes->Clock);
    __SetFirmware(&bus->Gpio, nodes->Gpio);
    __SetFirmware(&bus->Mac, nodes->Mac);
    g_clockDeviceId = bus->Clock.DeviceId;
    g_gpioDeviceId = bus->Gpio.DeviceId;
    __DriverReset();
}

// Sends a request to a child through its bus operations, as the registry
// does: the bus takes its own lock.
static oserr_t
__Request(
    _In_    struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    oserr_t status;

    status = g_rp1ChildBusOperations.Control(child, principal, request, buffer, length);
    CHECK(!g_dependencyLockHeld && g_busLocks == 0);
    return status;
}

static oserr_t
__Stage(
    _In_ struct Rp1Child*  child,
    _In_ uuid_t            principal,
    _In_ enum DeviceStage  stage)
{
    return __Request(child, principal, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
}

static oserr_t
__Controller(
    _In_ struct Rp1Child*    child,
    _In_ uuid_t              principal,
    _In_ enum OSIOCtlRequest request,
    _In_ uint32_t            kinds)
{
    struct DeviceControllerRequest body = { .Kinds = kinds };

    return __Request(child, principal, request, &body, sizeof(body));
}

static oserr_t
__AskClockRate(
    _In_  struct Rp1Child* child,
    _In_  uuid_t           principal,
    _In_  uint32_t         index,
    _Out_ uint64_t*        rate)
{
    struct DeviceClockRequest request = { .Index = index };
    oserr_t                   status;

    status = __Request(child, principal, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request));
    *rate = request.Rate;
    return status;
}

// Tells whether a node has a registered owner.
static int
__Registered(
    _In_ uint32_t node)
{
    for (struct DmDependencyOwner* owner = g_owners; owner != NULL; owner = owner->Next) {
        if (owner->Node == node) {
            return 1;
        }
    }
    return 0;
}

// The waiting check of the RP1 bus, as publication and release make it.
static int
__Waits(
    _In_ struct Rp1Child* child)
{
    int waits;

    usched_mtx_lock(&child->Bus->Lock);
    DmDependencyLock();
    waits = DmConsumerWaitingCheck(&child->Consumer, DmWaitingLogNone);
    DmDependencyUnlock();
    usched_mtx_unlock(&child->Bus->Lock);
    return waits;
}

// Gives the children their dependency records, as Rp1BusCreate does. The
// plan of the UART is decoded here, so a case that changes "pinctrl-0" or
// enables a node does so before this call. No owner is registered: the
// blocks get theirs from the rp1 driver.
static void
__CollectBus(
    _InOut_ struct __Bus* bus)
{
    for (struct Rp1Child* child = bus->Bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    CHECK(g_owners == NULL);
}

// The rp1 driver prepares the clock block and enables it as a clock
// controller, as modules/platform/rp1 does. The clock node gets its owner.
static void
__EnableClocks(
    _InOut_ struct __Bus* bus)
{
    CHECK(__Stage(&bus->Clock, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus->Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(bus->Clock.Consumer.Controller != NULL && __Registered(bus->Clock.Firmware.NodeOffset));
}

// The rp1 driver prepares the GPIO block and enables it as a GPIO and pin
// controller. The GPIO node gets the pin owner, and its lines can be driven.
static void
__EnableGpio(
    _InOut_ struct __Bus* bus)
{
    uint32_t node = bus->Gpio.Firmware.NodeOffset;

    CHECK(__Stage(&bus->Gpio, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus->Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(bus->Gpio.Consumer.Controller != NULL && __Registered(node));
    DmDependencyLock();
    CHECK(DmGpioIsReady(node));
    DmDependencyUnlock();
}

static void
__StartBus(
    _InOut_ struct __Bus* bus)
{
    __CollectBus(bus);
    __EnableClocks(bus);
    __EnableGpio(bus);
    __DriverClearLog();
}

// Tells whether the fake driver has a pin setting applied on any line.
static int
__AnyPinApplied(void)
{
    for (uint32_t line = 0; line < GPIO_LINES; line++) {
        if (g_driver.Applied[line]) {
            return 1;
        }
    }
    return 0;
}

// Ends a bus whose children have stopped: the rp1 driver gives both
// controllers back and stops both blocks. Nothing may be left afterwards.
static void
__EndBus(
    _InOut_ struct __Bus* bus)
{
    if (bus->Clock.Consumer.Controller != NULL) {
        CHECK(__Controller(&bus->Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    }
    if (bus->Gpio.Consumer.Controller != NULL) {
        CHECK(__Controller(&bus->Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE,
            DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EOK);
    }
    CHECK(bus->Clock.Consumer.Controller == NULL && !__Registered(bus->Clock.Firmware.NodeOffset));
    CHECK(bus->Gpio.Consumer.Controller == NULL && !__Registered(bus->Gpio.Firmware.NodeOffset));
    CHECK(__Stage(&bus->Clock, DRIVER, DeviceStop) == OS_EOK);
    CHECK(__Stage(&bus->Gpio, DRIVER, DeviceStop) == OS_EOK);
    for (struct Rp1Child* child = bus->Bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(g_owners == NULL && g_controllers == NULL && !__AnyPinApplied());
    CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_jobCount == 0);
}

// The device is not prepared and holds nothing, the driver has no pin
// setting applied, and clk_uart is stopped again with no user left.
static void
__CheckUnchanged(
    _In_ struct __Bus*    bus,
    _In_ struct Rp1Child* uart)
{
    CHECK(uart->Consumer.Preparation == NULL && !DmConsumerIsPrepared(&uart->Consumer));
    CHECK(!__AnyPinApplied());
    CHECK(!g_driver.Running[CLOCK_UART]);
    CHECK(DmDependencyUsers(bus->Clock.Firmware.NodeOffset, FdtPlatformClock) == 0);
    CHECK(DmDependencyUsers(bus->Gpio.Firmware.NodeOffset, FdtPlatformPins) == 0);
}

/******************************************************************************
 * The cases.
 *****************************************************************************/

static void
__TestPrepareAndStop(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus bus;
    uint64_t     rate = 0;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    // Every child has the plan of its own node. The UART names its clocks
    // and pin states. The clock block names only its fixed crystal, so it
    // never waits.
    CHECK(bus.Uart.Consumer.PlanCount != 0 && !__Waits(&bus.Clock));

    // No clock rate before prepare, and no prepare without a process.
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_EBUSY);
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, DRIVER) == OS_EBUSY);
    CHECK(__Stage(&bus.Uart, UUID_INVALID, DevicePrepare) == OS_EPERMISSIONS);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStart) == OS_EBUSY);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Requests == 0 && g_driver.PinRequests == 0);

    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&bus.Uart.Consumer, DRIVER));

    // clk_uart: the driver is asked whether it runs, and started once. The
    // phase output runs already and is only asked about.
    CHECK(g_driver.GetEnabled[CLOCK_UART] == 1 && g_driver.Starts[CLOCK_UART] == 1);
    CHECK(g_driver.GetEnabled[CLOCK_SYS_PHASE] == 1 && g_driver.Starts[CLOCK_SYS_PHASE] == 0);
    CHECK(g_driver.Running[CLOCK_UART] && g_driver.Requests == 3);
    CHECK(DmDependencyUsers(bus.Clock.Firmware.NodeOffset, FdtPlatformClock) == 2);
    CHECK(DmDependencyUsers(bus.Gpio.Firmware.NodeOffset, FdtPlatformPins) == 1);

    // The clocks come first in the plan, then the pin state. Its pins go to
    // the driver in tree order with the strings of the tree: GPIO 14 (TX, no
    // bias) and GPIO 15 (RX, pull-up), both with the function "uart0".
    CHECK(g_driver.CallCount == 3 && g_driver.PinRequests == 2);
    CHECK(__Logged(0, CallClockStart, CLOCK_UART));
    CHECK(__Logged(1, CallApply, 14U) && g_driver.Calls[1].Value == FdtPinBiasNone);
    CHECK(__Logged(2, CallApply, 15U) && g_driver.Calls[2].Value == FdtPinBiasPullUp);
    CHECK(!strcmp(g_driver.Calls[1].Function, "uart0") && !strcmp(g_driver.Calls[2].Function, "uart0"));
    CHECK(g_driver.Applied[14] && g_driver.Applied[15] && !g_driver.Applied[16]);

    // A second prepare is a no-op.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK && g_driver.CallCount == 3 && g_driver.Requests == 3);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStart) == OS_EOK);

    // The clock rate comes from the driver: clk_uart for clock 0 and the
    // phase output for clock 1. The node names no third clock.
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_EOK && rate == UART_RATE);
    CHECK(g_driver.RateReads[CLOCK_UART] == 1);
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 1, &rate) == OS_EOK && rate == PHASE_RATE);
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 2, &rate) == OS_ENOENT);
    CHECK(__AskClockRate(&bus.Uart, OTHER, 0, &rate) == OS_EPERMISSIONS);
    {
        struct DeviceClockRequest bad = { .Index = 0, .Reserved = 1 };
        CHECK(__Request(&bus.Uart, DRIVER, OSIOCTLREQUEST_CLOCK_RATE, &bad, sizeof(bad)) == OS_EINVALPARAMS);
        CHECK(__Request(&bus.Uart, DRIVER, OSIOCTLREQUEST_CLOCK_RATE, &bad, 4) == OS_EINVALPARAMS);
    }
    // A failed rate read is passed on, and the device stays prepared.
    g_driver.RateStatus[CLOCK_UART] = OS_ETIMEOUT;
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_ETIMEOUT && DmConsumerIsPrepared(&bus.Uart.Consumer));
    g_driver.RateStatus[CLOCK_UART] = OS_EOK;
    // The GPIO block names no clock, so the answer is the one a platform
    // device without that clock gets. The clock block names the fixed
    // crystal, whose rate comes from the tree.
    CHECK(__AskClockRate(&bus.Gpio, DRIVER, 0, &rate) == OS_ENOENT);
    CHECK(__AskClockRate(&bus.Clock, DRIVER, 0, &rate) == OS_EOK && rate == 50000000U);

    // Interrupt reservations follow the preparing process.
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, DRIVER) == OS_EOK);
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, UUID_INVALID) == OS_EOK);
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, OTHER) == OS_EPERMISSIONS);
    // The clock block names only its fixed crystal, and the GPIO block
    // names nothing, so neither needs a preparation for DMA or interrupts.
    CHECK(Rp1ChildRequirePrepared(&bus.Clock, OTHER) == OS_EOK);
    CHECK(Rp1ChildRequirePrepared(&bus.Gpio, OTHER) == OS_EOK);
    CHECK(__Stage(&bus.Uart, OTHER, DeviceStop) == OS_EPERMISSIONS);

    // While the driver holds the interrupt source, stop is refused and
    // nothing changes.
    bus.Bus.Runtime = &bus.Runtime;
    bus.Runtime.Sources[25].Owner = &bus.Uart;
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EBUSY);
    CHECK(DmConsumerIsPrepared(&bus.Uart.Consumer) && g_driver.CallCount == 3);
    bus.Runtime.Sources[25].Owner = NULL;

    // During removal, prepare and start are refused, stop still works.
    bus.Bus.State = Rp1BusRemoving;
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, DRIVER) == OS_EBUSY);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStart) == OS_EBUSY);

    // Stop gives back the pins in reverse order, then stops clk_uart.
    bus.Bus.Runtime = NULL;
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Stops[CLOCK_UART] == 1 && g_driver.Stops[CLOCK_SYS_PHASE] == 0);
    CHECK(g_driver.CallCount == 6);
    CHECK(__Logged(3, CallRestore, 15U) && __Logged(4, CallRestore, 14U) && __Logged(5, CallClockStop, CLOCK_UART));
    bus.Bus.State = Rp1BusRunning;
    __EndBus(&bus);
    printf("RP1 UART prepare and stop: passed\n");
}

static void
__TestFailedPinRequests(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus bus;

    // A failed apply at either pin gives back the pins applied before it, in
    // reverse order, stops the clock again and leaves no token. The error of
    // the driver reaches the UART driver.
    for (unsigned int failure = 1; failure <= 2; failure++) {
        __BuildBus(&bus, nodes);
        __StartBus(&bus);
        g_driver.FailApply = failure;
        g_driver.FailStatus = OS_ETIMEOUT;
        CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ETIMEOUT);
        __CheckUnchanged(&bus, &bus.Uart);
        CHECK(g_driver.Applies == failure && g_driver.Restores == failure - 1U);
        if (failure == 2) {
            CHECK(__Logged(3, CallRestore, 14U));
        }
        CHECK(__Logged(g_driver.CallCount - 1U, CallClockStop, CLOCK_UART));
        __EndBus(&bus);
    }

    // A pin the driver refuses with OS_ENOTSUPPORTED is a failed request,
    // so the prepare reports OS_EDEVFAULT.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    g_driver.FailApply = 2;
    g_driver.FailStatus = OS_ENOTSUPPORTED;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EDEVFAULT);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);

    // The second apply fails and the restore of the first pin fails too.
    // The prepare reports the error of the restore, as GPIO 14 stays applied.
    // The next prepare restores it first and applies both pins again.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    g_driver.FailApply = 2;
    g_driver.FailRestore = 1;
    g_driver.FailStatus = OS_EUNKNOWN;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EUNKNOWN);
    CHECK(bus.Uart.Consumer.Preparation == NULL && g_driver.Applied[14] && !g_driver.Running[CLOCK_UART]);
    __DriverClearLog();
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Logged(1, CallRestore, 14U) && __Logged(2, CallApply, 14U) && __Logged(3, CallApply, 15U));
    CHECK(g_driver.Applied[14] && g_driver.Applied[15]);

    // A stop whose restore of GPIO 15 fails keeps the pin state, and the
    // clock with it. The next stop restores both pins, then the clock.
    __DriverClearLog();
    g_driver.FailRestore = 1;
    g_driver.FailStatus = OS_ETIMEOUT;
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_ETIMEOUT);
    CHECK(g_driver.Running[CLOCK_UART] && g_driver.Applied[15] && bus.Uart.Consumer.Preparation != NULL);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    CHECK(__Logged(1, CallRestore, 15U) && __Logged(2, CallRestore, 14U) && __Logged(3, CallClockStop, CLOCK_UART));
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);

    // An RP1 that is not C0 (here the chip ID of B0) is refused before any
    // request goes to the driver.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    bus.Bus.ChipId = 0x10001927;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Requests == 0 && g_driver.PinRequests == 0);
    __EndBus(&bus);
    printf("RP1 UART failed pin requests: passed\n");
}

static void
__TestFailedDriver(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus bus;
    uint64_t     rate;

    // The driver fails to tell whether clk_uart runs. Nothing is started,
    // the prepare fails with the driver's error and leaves no token. The
    // controller still works, as the driver answered.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    g_driver.GetEnabledStatus[CLOCK_UART] = OS_EUNKNOWN;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EUNKNOWN);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Starts[CLOCK_UART] == 0 && bus.Clock.Consumer.Controller->State == DmControllerWorking);
    g_driver.GetEnabledStatus[CLOCK_UART] = OS_EOK;

    // The driver fails to start clk_uart. OS_ENOTSUPPORTED from a driver is
    // a failed request, so the prepare reports OS_EDEVFAULT.
    g_driver.StartStatus[CLOCK_UART] = OS_ENOTSUPPORTED;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EDEVFAULT);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Starts[CLOCK_UART] == 1 && g_driver.Stops[CLOCK_UART] == 0 && g_driver.PinRequests == 0);
    g_driver.StartStatus[CLOCK_UART] = OS_EOK;

    // clk_uart starts, then the phase output fails. clk_uart is stopped again.
    g_driver.GetEnabledStatus[CLOCK_SYS_PHASE] = OS_ETIMEOUT;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ETIMEOUT);
    CHECK(g_driver.Starts[CLOCK_UART] == 2 && g_driver.Stops[CLOCK_UART] == 1);
    __CheckUnchanged(&bus, &bus.Uart);
    g_driver.GetEnabledStatus[CLOCK_SYS_PHASE] = OS_EOK;

    // With the driver answering again, the UART can be prepared and stopped.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_EOK && rate == UART_RATE);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);

    // The driver is gone. The first clock request ends the clock
    // controller, the prepare fails, and the ended record, which nobody
    // uses, is freed with the request. The UART waits for a clock owner
    // again.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    g_driver.ClockGone = 1;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ECONNABORTED);
    CHECK(g_driver.Requests == 1 && bus.Uart.Consumer.Preparation == NULL);
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(bus.Clock.Firmware.NodeOffset));
    CHECK(__Waits(&bus.Uart));
    g_driver.ClockGone = 0;
    __EndBus(&bus);

    // The same for the GPIO block. The first pin request ends its
    // controller, clk_uart is stopped again, and the UART waits for a pin
    // owner.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    g_driver.GpioGone = 1;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ECONNABORTED);
    CHECK(g_driver.PinRequests == 1 && bus.Uart.Consumer.Preparation == NULL && !g_driver.Running[CLOCK_UART]);
    CHECK(bus.Gpio.Consumer.Controller == NULL && !__Registered(bus.Gpio.Firmware.NodeOffset));
    CHECK(__Waits(&bus.Uart));
    g_driver.GpioGone = 0;
    __EndBus(&bus);
    printf("RP1 UART failed driver requests: passed\n");
}

static void
__TestFirmwareVariants(
    _In_ struct __SerialNodes* nodes)
{
    struct FdtResources* uart = (void*)nodes->Uart;
    struct FdtResources* entry;
    struct FdtResources  savedUart = *uart;
    struct FdtResources  savedEntry;
    struct FdtProperty   uartProperties[32];
    struct FdtProperty   entryProperties[32];
    struct FdtResources* flowEntry;
    struct FdtResources  savedFlowEntry;
    struct __Bus         bus;
    uint8_t              groups[8];
    uint32_t             length;
    const char           names[] = "apb_pclk\0uartclk";

    // Locate the RX entry of the TX/RX group to change its properties.
    entry = NULL;
    for (uint32_t offset = nodes->Pins->NodeOffset + 1; entry == NULL; offset++) {
        const struct FdtResources* candidate = FdtTreeNode(nodes->Tree, offset);
        if (candidate != NULL && !strcmp(candidate->Name, "pin_rxd")) {
            entry = (void*)candidate;
        }
        CHECK(offset < nodes->Pins->NodeOffset + 512U);
    }
    savedEntry = *entry;

    // Locate the first entry of the CTS/RTS group as well.
    CHECK(nodes->FlowPins != NULL);
    flowEntry = NULL;
    for (uint32_t offset = nodes->FlowPins->NodeOffset + 1; flowEntry == NULL; offset++) {
        const struct FdtResources* candidate = FdtTreeNode(nodes->Tree, offset);
        if (candidate != NULL && FdtProperty(&candidate->View, "pins", &length) != NULL) {
            flowEntry = (void*)candidate;
        }
        CHECK(offset < nodes->FlowPins->NodeOffset + 512U);
    }
    savedFlowEntry = *flowEntry;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);

    // TX named twice, and two biases on one entry. deviced refuses the pin
    // state before it asks the driver, and the clock that was started for
    // the device is stopped again.
    memcpy(entryProperties, entry->View.Properties, entry->View.PropertyCount * sizeof(*entryProperties));
    __SetProperty(entry, entryProperties, "pins", "gpio14", 7);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EINVALPARAMS);
    __SetProperty(entry, entryProperties, "pins", "gpio15", 7);
    __SetProperty(entry, entryProperties, "bias-disable", "", 0);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EINVALPARAMS);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.PinRequests == 0 && g_driver.Starts[CLOCK_UART] == 2 && g_driver.Stops[CLOCK_UART] == 2);
    *entry = savedEntry;

    // Clock names in another order. The names are the driver's to read, so
    // deviced prepares the UART with the clocks of its plan.
    memcpy(uartProperties, uart->View.Properties, uart->View.PropertyCount * sizeof(*uartProperties));
    __SetProperty(uart, uartProperties, "clock-names", names, sizeof(names));
    uart->ClockNames = (const uint8_t*)names;
    uart->ClockNamesLength = sizeof(names);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK && g_driver.Starts[CLOCK_UART] == 3);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK && g_driver.Stops[CLOCK_UART] == 3);
    *uart = savedUart;
    __EndBus(&bus);

    // Two groups, as the overlay names with its ctsrts option: all four
    // lines go to the driver in tree order, CTS with a pull-up, and come
    // back in reverse order.
    memcpy(uartProperties, uart->View.Properties, uart->View.PropertyCount * sizeof(*uartProperties));
    memcpy(groups, FdtProperty(&uart->View, "pinctrl-0", &length), 4);
    CHECK(length == 4);
    groups[4] = (uint8_t)(nodes->FlowPins->Phandle >> 24);
    groups[5] = (uint8_t)(nodes->FlowPins->Phandle >> 16);
    groups[6] = (uint8_t)(nodes->FlowPins->Phandle >> 8);
    groups[7] = (uint8_t)nodes->FlowPins->Phandle;
    __SetProperty(uart, uartProperties, "pinctrl-0", groups, sizeof(groups));
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.Applies == 4);
    for (uint32_t pin = 14U; pin <= 17U; pin++) {
        CHECK(__Logged(pin - 13U, CallApply, pin) && !strcmp(g_driver.Functions[pin], "uart0"));
    }
    CHECK(g_driver.Biases[16] == FdtPinBiasPullUp);
    __DriverClearLog();
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    for (uint32_t pin = 14U; pin <= 17U; pin++) {
        CHECK(__Logged(17U - pin, CallRestore, pin));
    }
    __CheckUnchanged(&bus, &bus.Uart);

    // A line that both groups name is refused: the second pin state cannot
    // take a line the first one holds. deviced refuses it before it asks the
    // driver, and the first state and the clock are given back.
    memcpy(entryProperties, flowEntry->View.Properties,
        flowEntry->View.PropertyCount * sizeof(*entryProperties));
    __SetProperty(flowEntry, entryProperties, "pins", "gpio15", 7);
    __DriverClearLog();
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EBUSY);
    CHECK(g_driver.Applies == 2 && g_driver.Restores == 2);
    __CheckUnchanged(&bus, &bus.Uart);
    *flowEntry = savedFlowEntry;
    __EndBus(&bus);

    // The same group twice is one pin state with two users. It is applied
    // once and restored once.
    memcpy(&groups[4], groups, 4);
    __SetProperty(uart, uartProperties, "pinctrl-0", groups, sizeof(groups));
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.Applies == 2 && DmDependencyUsers(bus.Gpio.Firmware.NodeOffset, FdtPlatformPins) == 2);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    CHECK(g_driver.Restores == 2);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);

    // Without a pin state only the clock is started.
    uart->View.PropertyCount = 0;
    for (uint32_t i = 0; i < savedUart.View.PropertyCount; i++) {
        if (strncmp(savedUart.View.Properties[i].Name, "pinctrl-", 8) != 0) {
            uartProperties[uart->View.PropertyCount++] = savedUart.View.Properties[i];
        }
    }
    uart->View.Properties = uartProperties;
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.PinRequests == 0 && g_driver.Running[CLOCK_UART]);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);
    *uart = savedUart;
    printf("RP1 UART firmware variants: passed\n");
}

static void
__TestSharedClock(
    _In_ struct __SerialNodes* nodes)
{
    struct FdtResources* secondNode = (void*)nodes->SecondUart;
    struct FdtResources  savedSecond = *secondNode;
    struct FdtProperty   secondProperties[32];
    struct __Bus         bus;
    struct Rp1Child      second;
    uint64_t             rate = 0;

    // UART1 joins the bus. The bundled trees keep it disabled and give it
    // "pinctrl-names" without a pin state, which an overlay would add. The
    // test enables it and takes the pin properties away, so it names
    // clk_uart like UART0 and no pin state.
    secondNode->Disabled = 0;
    secondNode->View.PropertyCount = 0;
    for (uint32_t i = 0; i < savedSecond.View.PropertyCount; i++) {
        CHECK(secondNode->View.PropertyCount < 32);
        if (strncmp(savedSecond.View.Properties[i].Name, "pinctrl-", 8) != 0) {
            secondProperties[secondNode->View.PropertyCount++] = savedSecond.View.Properties[i];
        }
    }
    secondNode->View.Properties = secondProperties;
    __BuildBus(&bus, nodes);
    memset(&second, 0, sizeof(second));
    second.Bus = &bus.Bus;
    second.DeviceId = 34;
    __SetFirmware(&second, nodes->SecondUart);
    bus.Mac.Next = &second;
    __StartBus(&bus);

    // Both share clk_uart. The first UART has the driver start it, and the
    // second one only joins: the driver is not asked again.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.GetEnabled[CLOCK_UART] == 1 && g_driver.Starts[CLOCK_UART] == 1);
    CHECK(__Stage(&second, OTHER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.GetEnabled[CLOCK_UART] == 1 && g_driver.Starts[CLOCK_UART] == 1);
    CHECK(g_driver.Applies == 2);
    CHECK(DmDependencyUsers(bus.Clock.Firmware.NodeOffset, FdtPlatformClock) == 4);
    CHECK(__AskClockRate(&second, OTHER, 0, &rate) == OS_EOK && rate == UART_RATE);

    // When the first UART stops, its pins go back, and the clock keeps
    // running for the second one.
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    CHECK(g_driver.Restores == 2);
    CHECK(g_driver.Stops[CLOCK_UART] == 0 && g_driver.Running[CLOCK_UART]);
    CHECK(__AskClockRate(&second, OTHER, 0, &rate) == OS_EOK && rate == UART_RATE);

    // The last UART to stop has the driver stop the clock, once.
    CHECK(__Stage(&second, OTHER, DeviceStop) == OS_EOK);
    CHECK(g_driver.Stops[CLOCK_UART] == 1);
    __CheckUnchanged(&bus, &bus.Uart);
    __CheckUnchanged(&bus, &second);
    __EndBus(&bus);
    *secondNode = savedSecond;
    printf("RP1 UART shared clock: passed\n");
}

static void
__TestDisabledNode(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus bus;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOENT);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);
    printf("RP1 UART disabled in the tree: refused\n");
}

static void
__TestControllerRequests(
    _In_ struct __SerialNodes* nodes)
{
    struct DeviceControllerRequest body = { .Kinds = DEVICE_CONTROLLER_CLOCK };
    struct __Bus                   bus;
    uint32_t                       clockNode;

    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    __EnableGpio(&bus);
    clockNode = bus.Clock.Firmware.NodeOffset;

    // The pin owner is there. Without a clock owner the UART waits, and its
    // prepare fails before any request.
    CHECK(__Waits(&bus.Uart) && !__Waits(&bus.Clock) && !__Waits(&bus.Gpio));
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);

    // The clock block must be prepared by the process that enables it.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Stage(&bus.Clock, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Clock, OTHER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) ==
        OS_EPERMISSIONS);

    // The firmware, I2C, reset and power domain kinds are refused on the RP1
    // bus, alone or with others. The GPIO kind passes the bus, but the clock node is no
    // GPIO controller.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_FIRMWARE) == OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_RESET) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_RESET) == OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_POWER_DOMAIN) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_ENOENT);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, 0) == OS_EINVALPARAMS);
    // A bit that names no kind makes the mask invalid, with or without a
    // kind next to it.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, 0x80U) == OS_EINVALPARAMS);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_CLOCK | 0x80U) == OS_EINVALPARAMS);
    CHECK(__Request(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, &body, 2) == OS_EINVALPARAMS);
    CHECK(__Request(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, NULL, sizeof(body)) == OS_EINVALPARAMS);

    // No enable while the bus shuts down.
    bus.Bus.State = Rp1BusRemoving;
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    bus.Bus.State = Rp1BusRunning;
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(clockNode) && g_jobCount == 0);

    // The driver of the clock block enables it. The clock node gets an owner
    // and the UART stops waiting. No request goes to the driver yet.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(bus.Clock.Consumer.Controller != NULL && __Registered(clockNode) && !__Waits(&bus.Uart));
    CHECK(bus.Clock.Consumer.Controller->Target.DeviceId == bus.Clock.DeviceId);
    CHECK(g_driver.Requests == 0);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EEXISTS);

    // The clock block stays prepared while it works as a controller.
    CHECK(__Stage(&bus.Clock, DRIVER, DeviceStop) == OS_EBUSY);

    // A disable while the UART holds clk_uart is refused, and the owner
    // stays. Another process cannot disable it, and a kind that is not
    // enabled cannot be disabled.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Registered(clockNode) && bus.Clock.Consumer.Controller != NULL);
    CHECK(__Controller(&bus.Clock, OTHER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) ==
        OS_EPERMISSIONS);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_GPIO) == OS_ENOENT);

    // During removal a disable still works, so the driver can give the
    // controller back. The UART stops first.
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    bus.Bus.State = Rp1BusRemoving;
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    bus.Bus.State = Rp1BusRunning;
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(clockNode) && __Waits(&bus.Uart));
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_ENOENT);
    CHECK(g_driver.Starts[CLOCK_UART] == 1 && g_driver.Stops[CLOCK_UART] == 1);

    // The enable found no waiting child, as nothing was published.
    CHECK(g_jobCount == 0);
    __EndBus(&bus);
    printf("RP1 clock block controller requests: passed\n");
}

static void
__TestGpioControllerRequests(
    _In_ struct __SerialNodes* nodes)
{
    uint32_t     gpioKinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS;
    struct __Bus bus;
    uint32_t     gpioNode;

    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    __EnableClocks(&bus);
    gpioNode = bus.Gpio.Firmware.NodeOffset;

    // The clock owner is there. Without a pin owner the UART waits, and its
    // prepare fails before any pin request, with clk_uart stopped again.
    CHECK(__Waits(&bus.Uart) && !__Waits(&bus.Gpio));
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.PinRequests == 0);

    // The GPIO block must be prepared by the process that enables it.
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds) == OS_EBUSY);
    CHECK(__Stage(&bus.Gpio, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Gpio, OTHER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds) == OS_EPERMISSIONS);

    // The firmware and I2C kinds are refused, alone or with the GPIO kinds,
    // and the enable leaves nothing behind.
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_FIRMWARE) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds | DEVICE_CONTROLLER_FIRMWARE) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds | DEVICE_CONTROLLER_I2C) ==
        OS_ENOTSUPPORTED);
    bus.Bus.State = Rp1BusRemoving;
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds) == OS_EBUSY);
    bus.Bus.State = Rp1BusRunning;
    CHECK(bus.Gpio.Consumer.Controller == NULL && !__Registered(gpioNode));
    DmDependencyLock();
    CHECK(!DmGpioIsReady(gpioNode));
    DmDependencyUnlock();

    // The driver of the GPIO block enables both kinds. The GPIO node gets
    // the pin owner, its lines can be driven, and the UART stops waiting.
    // No request goes to the driver yet.
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds) == OS_EOK);
    CHECK(bus.Gpio.Consumer.Controller != NULL && bus.Gpio.Consumer.Controller->Kinds == gpioKinds);
    CHECK(bus.Gpio.Consumer.Controller->Target.DeviceId == bus.Gpio.DeviceId);
    CHECK(bus.Gpio.Consumer.Controller->PinsNode == gpioNode && bus.Gpio.Consumer.Controller->GpioNode == gpioNode);
    CHECK(__Registered(gpioNode) && !__Waits(&bus.Uart) && g_driver.PinRequests == 0);
    DmDependencyLock();
    CHECK(DmGpioIsReady(gpioNode));
    DmDependencyUnlock();
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EEXISTS);

    // The GPIO block stays prepared while it works as a controller.
    CHECK(__Stage(&bus.Gpio, DRIVER, DeviceStop) == OS_EBUSY);

    // While the UART holds its pin state, the pin kind cannot be disabled,
    // alone or with the GPIO kind, and the owner stays. Another process
    // cannot disable either kind.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(Rp1ChildControllerInUse(&bus.Gpio));
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, gpioKinds) == OS_EBUSY);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_PINS) == OS_EBUSY);
    CHECK(__Controller(&bus.Gpio, OTHER, OSIOCTLREQUEST_CONTROLLER_DISABLE, gpioKinds) == OS_EPERMISSIONS);
    CHECK(__Registered(gpioNode) && bus.Gpio.Consumer.Controller->Kinds == gpioKinds);

    // Once the UART has stopped, the driver gives both kinds back. The UART
    // waits for a pin owner again.
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(!Rp1ChildControllerInUse(&bus.Gpio));
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, gpioKinds) == OS_EOK);
    CHECK(bus.Gpio.Consumer.Controller == NULL && !__Registered(gpioNode) && __Waits(&bus.Uart));
    __EndBus(&bus);
    printf("RP1 GPIO block controller requests: passed\n");
}

// Publishes the four children of a collected bus with no owner registered.
// Every child that needs one waits.
static void
__PublishBus(
    _InOut_ struct __Bus*              bus,
    _InOut_ struct DmPublicationGroup* group)
{
    for (struct Rp1Child* child = bus->Bus.Children; child != NULL; child = child->Next) {
        child->DeviceId = UUID_INVALID;
    }
    g_publishedCount = 0;
    g_boundCount = 0;
    CHECK(Rp1BusPublish(&bus->Bus, &bus->Parent, group) == OS_EOK && g_publishedCount == 4);
    g_clockDeviceId = bus->Clock.DeviceId;
    g_gpioDeviceId = bus->Gpio.DeviceId;
}

// Runs the cleanup after the end of a driver's process (below).
static void __LostRun(struct Rp1Child* child);

// The two DWC3 USB controllers, whose driver is xhci. usb@200000 names the
// pin state usb_vbus_pins (GPIO 42 and 43 with the function "vbus1"), so it
// waits for the GPIO block's pin owner and is released by its enable.
// usb@300000 names nothing on the Pi 5 trees and is bound at once. The pin
// state goes back with a stop and with the end of the driver's process.
static void
__TestUsbControllers(
    _In_ struct __SerialNodes* nodes)
{
    struct DmPublicationGroup group = { 0 };
    struct __Bus              bus;
    struct Rp1Child           usb = { 0 };
    struct Rp1Child           secondUsb = { 0 };

    if (nodes->Usb == NULL || nodes->SecondUsb == NULL || nodes->SecondUsb->Disabled) {
        return;
    }

    __BuildBus(&bus, nodes);
    bus.Mac.Next = &usb;
    usb.Next = &secondUsb;
    usb.Bus = secondUsb.Bus = &bus.Bus;
    __SetFirmware(&usb, nodes->Usb);
    __SetFirmware(&secondUsb, nodes->SecondUsb);
    __CollectBus(&bus);
    CHECK(usb.Consumer.PlanCount == 1 && usb.Consumer.Plan[0].Kind == FdtPlatformPins);
    CHECK(secondUsb.Consumer.PlanCount == 0);

    for (struct Rp1Child* child = bus.Bus.Children; child != NULL; child = child->Next) {
        child->DeviceId = UUID_INVALID;
    }
    g_publishedCount = 0;
    g_boundCount = 0;
    CHECK(Rp1BusPublish(&bus.Bus, &bus.Parent, &group) == OS_EOK && g_publishedCount == 6);
    g_clockDeviceId = bus.Clock.DeviceId;
    g_gpioDeviceId = bus.Gpio.DeviceId;
    CHECK(usb.Consumer.Binding == DmConsumerBindingWaiting && !__BindingAllowed(usb.DeviceId));
    CHECK(secondUsb.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(secondUsb.DeviceId));

    // The clock block does not release it, the GPIO block does.
    __EnableClocks(&bus);
    CHECK(usb.Consumer.Binding == DmConsumerBindingWaiting);
    __EnableGpio(&bus);
    CHECK(usb.Consumer.Binding == DmConsumerBindingAllowed);
    // The UART and the MAC wait for the same blocks and are released with it.
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed &&
        bus.Mac.Consumer.Binding == DmConsumerBindingAllowed);
    __RunJobs();
    CHECK(g_boundCount == 3 && g_bound[2] == usb.DeviceId);
    __DriverClearLog();

    // Prepare applies the pin state, stop restores it.
    CHECK(Rp1ChildRequirePrepared(&usb, OTHER) == OS_EBUSY);
    CHECK(__Stage(&usb, OTHER, DevicePrepare) == OS_EOK);
    CHECK(Rp1ChildRequirePrepared(&usb, OTHER) == OS_EOK);
    CHECK(g_driver.Applied[42] && g_driver.Applied[43]);
    CHECK(!strcmp(g_driver.Functions[42], "vbus1") && !strcmp(g_driver.Functions[43], "vbus1"));
    CHECK(__Stage(&usb, OTHER, DeviceStop) == OS_EOK);
    CHECK(!g_driver.Applied[42] && !g_driver.Applied[43] && !DmConsumerIsPrepared(&usb.Consumer));

    // The process of the driver ends while the controller is prepared. The
    // cleanup gives the pin state back.
    CHECK(__Stage(&usb, OTHER, DevicePrepare) == OS_EOK && g_driver.Applied[42]);
    __LostRun(&usb);
    CHECK(!g_driver.Applied[42] && !g_driver.Applied[43] && !DmConsumerIsPrepared(&usb.Consumer));

    // The second controller needs no preparation for DMA or interrupts.
    CHECK(Rp1ChildRequirePrepared(&secondUsb, OTHER) == OS_EOK);
    __EndBus(&bus);
    printf("RP1 USB controllers: passed\n");
}

static void
__TestWaitingRelease(
    _In_ struct __SerialNodes* nodes)
{
    struct DmPublicationGroup group = { 0 };
    struct __Bus              bus;

    __BuildBus(&bus, nodes);
    __CollectBus(&bus);

    // Without any owner, the UART and the Ethernet MAC are published without
    // a driver. The clock block and the GPIO block are bound with the rest of
    // the group.
    __PublishBus(&bus, &group);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting && !__BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Consumer.Binding == DmConsumerBindingWaiting && !__BindingAllowed(bus.Mac.DeviceId));
    CHECK(bus.Clock.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Clock.DeviceId));
    CHECK(bus.Gpio.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Gpio.DeviceId));

    // The clock block comes first. The UART still misses its pin state, and
    // the MAC the controller of its PHY reset line, so both keep waiting.
    __EnableClocks(&bus);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting &&
        bus.Mac.Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(g_jobCount == 0);

    // The GPIO block comes last and releases both. A job that could not be
    // queued leaves both children waiting.
    g_jobsFail = 1;
    __EnableGpio(&bus);
    g_jobsFail = 0;
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting &&
        bus.Mac.Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(g_jobCount == 0 && g_boundCount == 0);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE,
        DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EOK);

    // The next enable releases them. The answer to the enable comes first:
    // the children are bound by the jobs, not inside the request.
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed &&
        bus.Mac.Consumer.Binding == DmConsumerBindingAllowed);
    CHECK(g_jobCount == 2 && g_boundCount == 0);
    __RunJobs();
    CHECK(g_boundCount == 2 && g_bound[0] == bus.Uart.DeviceId && g_bound[1] == bus.Mac.DeviceId);

    // A later enable on the bus releases nobody twice.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(g_jobCount == 0 && g_boundCount == 2);

    // Published again while every owner is registered, nothing waits.
    for (struct Rp1Child* child = bus.Bus.Children; child != NULL; child = child->Next) {
        child->DeviceId = UUID_INVALID;
    }
    CHECK(Rp1BusPublish(&bus.Bus, &bus.Parent, &group) == OS_EOK && g_publishedCount == 8);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Mac.DeviceId));
    __EndBus(&bus);

    // The other order: the GPIO block first leaves both children waiting for
    // their clocks, and the clock block releases them.
    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    __PublishBus(&bus, &group);
    __EnableGpio(&bus);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting &&
        bus.Mac.Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(g_jobCount == 0);
    __EnableClocks(&bus);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed &&
        bus.Mac.Consumer.Binding == DmConsumerBindingAllowed);
    CHECK(g_jobCount == 2);
    __RunJobs();
    CHECK(g_boundCount == 2 && g_bound[0] == bus.Uart.DeviceId && g_bound[1] == bus.Mac.DeviceId);
    __EndBus(&bus);

    // Published while the clocks and the pin states have their owners but
    // the GPIO block works as a pin controller only: the UART goes to its
    // driver with the group, and the MAC waits for the controller of its PHY
    // reset line, which the GPIO kind brings.
    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    __EnableClocks(&bus);
    CHECK(__Stage(&bus.Gpio, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    __PublishBus(&bus, &group);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Consumer.Binding == DmConsumerBindingWaiting && !__BindingAllowed(bus.Mac.DeviceId));
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(bus.Mac.Consumer.Binding == DmConsumerBindingAllowed && g_jobCount == 1);
    __RunJobs();
    CHECK(g_boundCount == 1 && g_bound[0] == bus.Mac.DeviceId);
    __EndBus(&bus);
    printf("RP1 children waiting for the clock block and the GPIO block: passed\n");
}

// The bus of the running case and the blocks that __EnableWhileUnpublished
// enables.
static struct __Bus* g_hookBus;
static int           g_hookEnablesGpio;

// Enables the clock block, and the GPIO block when the case asks for it, while
// the UART has its mark but no device ID yet.
static void
__EnableWhileUnpublished(
    _In_ struct Rp1Child* child)
{
    if (child != &g_hookBus->Uart) {
        return;
    }

    CHECK(child->Consumer.Binding == DmConsumerBindingWaiting && child->DeviceId == UUID_INVALID);
    g_clockDeviceId = g_hookBus->Clock.DeviceId;
    g_gpioDeviceId = g_hookBus->Gpio.DeviceId;
    __EnableClocks(g_hookBus);
    if (g_hookEnablesGpio) {
        __EnableGpio(g_hookBus);
    }
}

// The owners of the UART register while the bus publishes it. A release then
// finds no device ID, so it queues no job, and the group binds the UART.
static void
__TestWaitingDuringPublication(
    _In_ struct __SerialNodes* nodes)
{
    struct DmPublicationGroup group = { 0 };
    struct __Bus              bus;

    // Both blocks come in time. The MAC is published after that, so it never
    // waits.
    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    g_hookBus = &bus;
    g_hookEnablesGpio = 1;
    g_publishHook = __EnableWhileUnpublished;
    g_waitsLines = 0;
    g_jobCount = 0;
    __PublishBus(&bus, &group);
    CHECK(g_jobCount == 0 && g_waitsLines == 1);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Consumer.Binding == DmConsumerBindingAllowed && __BindingAllowed(bus.Mac.DeviceId));
    __EndBus(&bus);

    // Only the clock block comes in time. The UART still misses its pin state
    // and stays unbound, until the GPIO block releases it with a job.
    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    g_hookEnablesGpio = 0;
    __PublishBus(&bus, &group);
    g_publishHook = NULL;
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting && !__BindingAllowed(bus.Uart.DeviceId));
    __EnableGpio(&bus);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed && g_jobCount == 2);
    __RunJobs();
    CHECK(g_boundCount == 2 && g_bound[0] == bus.Uart.DeviceId && g_bound[1] == bus.Mac.DeviceId);
    __EndBus(&bus);
    printf("RP1 owners registered during the publication: passed\n");
}

// The callback of the bus releases nothing while the bus shuts down.
static void
__TestWaitingWhileShuttingDown(
    _In_ struct __SerialNodes* nodes)
{
    struct DmPublicationGroup group = { 0 };
    struct __Bus              bus;
    enum Rp1BusState          state;
    char                      line[128];

    // Every owner is there, but the binding jobs could not be queued, so the
    // UART and the MAC still wait.
    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    g_waitsLines = 0;
    __PublishBus(&bus, &group);
    CHECK(g_waitsLines == 2);
    g_jobsFail = 1;
    __EnableClocks(&bus);
    __EnableGpio(&bus);
    g_jobsFail = 0;
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting && g_jobCount == 0);

    state = bus.Bus.State;
    bus.Bus.State = Rp1BusRemoving;
    Rp1WaitingReleaseCallback(&bus.Bus);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting && g_jobCount == 0);

    bus.Bus.State = state;
    g_releaseLine[0] = '\0';
    Rp1WaitingReleaseCallback(&bus.Bus);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed && g_jobCount == 2);
    snprintf(line, sizeof(line), "RP1: %s has every dependency owner, binding its driver", bus.Mac.Firmware.Name);
    CHECK(!strcmp(g_releaseLine, line));
    __RunJobs();
    CHECK(g_boundCount == 2);
    __EndBus(&bus);
    printf("RP1 waiting release while the bus shuts down: passed\n");
}

static unsigned int g_otherBusCalls;
static unsigned int g_sameBusCalls;
static void*        g_otherBusContext;
static void*        g_sameBusContext;

static void
__OtherBusRelease(
    _In_ void* context)
{
    CHECK(context == g_otherBusContext);
    g_otherBusCalls++;
}

static void
__SameBusRelease(
    _In_ void* context)
{
    CHECK(context == g_sameBusContext);
    g_sameBusCalls++;
}

static void
__TestCrossBusWaitingRelease(
    _In_ struct __SerialNodes* nodes)
{
    struct DmWaitingBusListener sameListener = { 0 };
    struct DmWaitingBusListener otherListener = { 0 };
    struct __Bus                bus;
    int                         otherBusMarker = 0;

    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    g_otherBusCalls = 0;
    g_sameBusCalls = 0;
    g_sameBusContext = &bus.Bus;
    g_otherBusContext = &otherBusMarker;
    g_jobCount = 0;

    DmWaitingRegisterBus(&sameListener, __SameBusRelease, &bus.Bus);
    DmWaitingRegisterBus(&otherListener, __OtherBusRelease, &otherBusMarker);

    // Enabling a controller on this bus must notify the other bus asynchronously
    // without calling this bus's cross-bus callback.
    __EnableClocks(&bus);
    CHECK(g_otherBusCalls == 0 && g_sameBusCalls == 0 && g_jobCount >= 1);
    __RunJobs();
    CHECK(g_otherBusCalls == 1 && g_sameBusCalls == 0);

    // The GPIO block notifies the other bus as well. The camera regulators
    // of the Pi 5 are platform devices that need its lines.
    __EnableGpio(&bus);
    CHECK(g_otherBusCalls == 1 && g_jobCount >= 1);
    __RunJobs();
    CHECK(g_otherBusCalls == 2 && g_sameBusCalls == 0);

    // After unregistering the other bus, only one bus remains so no extra
    // cross-bus notification job is queued.
    DmWaitingUnregisterBus(&otherListener);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    g_jobCount = 0;
    __EnableClocks(&bus);
    CHECK(g_jobCount == 0);
    __RunJobs();
    CHECK(g_otherBusCalls == 2 && g_sameBusCalls == 0);

    DmWaitingUnregisterBus(&sameListener);
    __EndBus(&bus);
    printf("Cross-bus waiting release: passed\n");
}

static void
__TestRemoval(
    _In_ struct __SerialNodes* nodes)
{
    uint32_t        gpioKinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS;
    struct __Bus    bus;
    struct Rp1Bus   other;
    struct Rp1Child outside;
    uint64_t        rate;
    unsigned int    requests;

    // A UART of another bus uses the clock block and the GPIO block of this
    // one.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    other = (struct Rp1Bus) {
        .Host = &bus.Host, .Parent = &bus.Parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0
    };
    memset(&outside, 0, sizeof(outside));
    outside.Bus = &other;
    outside.DeviceId = 40;
    __SetFirmware(&outside, nodes->Uart);
    CHECK(Rp1ChildDependenciesCollect(&outside) == OS_EOK);
    CHECK(__Stage(&outside, DRIVER, DevicePrepare) == OS_EOK && g_driver.Running[CLOCK_UART]);
    CHECK(g_driver.Applied[14] && g_driver.Applied[15]);

    // The bus cannot be removed while either controller has a user, and the
    // driver cannot disable them.
    CHECK(Rp1ChildControllerInUse(&bus.Clock) && Rp1ChildControllerInUse(&bus.Gpio));
    CHECK(!Rp1ChildControllerInUse(&bus.Uart));
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EBUSY && bus.Bus.State == Rp1BusRunning);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, gpioKinds) == OS_EBUSY);

    // Once the UART of the other bus has stopped, neither controller has a
    // user and the removal can be prepared.
    CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK);
    CHECK(!Rp1ChildControllerInUse(&bus.Clock) && !Rp1ChildControllerInUse(&bus.Gpio));
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EOK);
    bus.Bus.State = Rp1BusRunning;

    // The registry removes the GPIO block while the UART holds its pin
    // state. The controller ends, the UART's stop sends no restore, and the
    // record is freed with the stop. The rp1 driver restores its pins in its
    // own teardown.
    CHECK(__Stage(&outside, DRIVER, DevicePrepare) == OS_EOK);
    atomic_store(&bus.Bus.HostBusReferences, 1);
    g_rp1ChildBusOperations.Release(&bus.Gpio);
    CHECK(atomic_load(&bus.Bus.HostBusReferences) == 0 && !g_dependencyLockHeld && g_busLocks == 0);
    CHECK(bus.Gpio.Consumer.Controller != NULL && bus.Gpio.Consumer.Controller->State == DmControllerEnded);
    CHECK(Rp1ChildControllerInUse(&bus.Gpio));
    requests = g_driver.PinRequests;
    CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK && g_driver.PinRequests == requests);
    CHECK(bus.Gpio.Consumer.Controller == NULL && !__Registered(bus.Gpio.Firmware.NodeOffset));
    CHECK(!Rp1ChildControllerInUse(&bus.Gpio));
    g_driver.Applied[14] = g_driver.Applied[15] = 0;

    // The UART can no longer be prepared: it waits for a pin owner.
    CHECK(__Waits(&outside));
    __EnableGpio(&bus);

    // The registry removes the clock block while the UART holds clk_uart.
    // The controller ends, so the UART's requests get an answer at once and
    // nothing more is sent to the driver.
    CHECK(__Stage(&outside, DRIVER, DevicePrepare) == OS_EOK);
    atomic_store(&bus.Bus.HostBusReferences, 1);
    g_rp1ChildBusOperations.Release(&bus.Clock);
    CHECK(bus.Clock.Consumer.Controller != NULL && bus.Clock.Consumer.Controller->State == DmControllerEnded);
    requests = g_driver.Requests;
    CHECK(__AskClockRate(&outside, DRIVER, 0, &rate) == OS_ENOTCONNECTED && g_driver.Requests == requests);

    // The ended controller still counts as in use, until the UART stops.
    // The stop sends no clock request, and the record is freed with it.
    CHECK(Rp1ChildControllerInUse(&bus.Clock));
    CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK && g_driver.Requests == requests);
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(bus.Clock.Firmware.NodeOffset));
    CHECK(!Rp1ChildControllerInUse(&bus.Clock));
    CHECK(Rp1ChildResourcesDestroy(&outside) == OS_EOK);
    __EndBus(&bus);
    printf("RP1 clock block and GPIO block removal: passed\n");
}

// Copies a modelled child into memory that Rp1BusDestroy frees.
static struct Rp1Child*
__HeapChild(
    _In_ const struct Rp1Child* model,
    _In_ struct Rp1Bus*         bus,
    _In_ struct Rp1Child*       next)
{
    struct Rp1Child* child = calloc(1, sizeof(struct Rp1Child));

    CHECK(child != NULL);
    child->Firmware = model->Firmware;
    child->DeviceId = model->DeviceId;
    child->Bus = bus;
    child->Next = next;
    return child;
}

static void
__TestDestroy(
    _In_ struct __SerialNodes* nodes)
{
    uint32_t         gpioKinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS;
    struct __Bus     model;
    struct Rp1Bus*   bus;
    struct Rp1Child* uart;
    struct Rp1Child* clock;
    struct Rp1Child* gpio;
    struct Rp1Bus    other;
    struct Rp1Child  outside;
    unsigned int     requests;
    unsigned int     pinRequests;

    for (int outsideUser = 0; outsideUser <= 1; outsideUser++) {
        // A bus that Rp1BusDestroy can free, with the UART, the clock block
        // and the GPIO block. The rp1 driver enables both blocks, and the
        // UART driver prepares its UART and never stops it.
        __BuildBus(&model, nodes);
        bus = calloc(1, sizeof(struct Rp1Bus));
        CHECK(bus != NULL);
        *bus = model.Bus;
        gpio = __HeapChild(&model.Gpio, bus, NULL);
        clock = __HeapChild(&model.Clock, bus, gpio);
        uart = __HeapChild(&model.Uart, bus, clock);
        bus->Children = uart;
        for (struct Rp1Child* child = bus->Children; child != NULL; child = child->Next) {
            CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
        }
        CHECK(__Stage(clock, DRIVER, DevicePrepare) == OS_EOK);
        CHECK(__Controller(clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
        CHECK(__Stage(gpio, DRIVER, DevicePrepare) == OS_EOK);
        CHECK(__Controller(gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, gpioKinds) == OS_EOK);
        CHECK(__Stage(uart, DRIVER, DevicePrepare) == OS_EOK && g_driver.Running[CLOCK_UART]);
        CHECK(g_driver.Applied[14] && g_driver.Applied[15]);

        // In the second round a UART of another bus holds clk_uart and the
        // pin state as well.
        if (outsideUser) {
            other = (struct Rp1Bus) {
                .Host = &model.Host, .Parent = &model.Parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0
            };
            memset(&outside, 0, sizeof(outside));
            outside.Bus = &other;
            outside.DeviceId = 40;
            outside.Firmware = uart->Firmware;
            CHECK(Rp1ChildDependenciesCollect(&outside) == OS_EOK);
            CHECK(__Stage(&outside, DRIVER, DevicePrepare) == OS_EOK);
        }

        // The children leave the registry without the drivers stopping them.
        // The registry ended no controller here, so the destroy does it.
        for (struct Rp1Child* child = bus->Children; child != NULL; child = child->Next) {
            child->DeviceId = UUID_INVALID;
        }
        requests = g_driver.Requests;
        pinRequests = g_driver.PinRequests;
        if (outsideUser) {
            // Both controllers end before the UART gives back clk_uart and
            // its pin state, so the driver is not asked. The bus is kept for
            // the other user.
            CHECK(Rp1BusDestroy(bus) == OS_EBUSY);
            CHECK(clock->Consumer.Controller != NULL && clock->Consumer.Controller->State == DmControllerEnded);
            CHECK(gpio->Consumer.Controller != NULL && gpio->Consumer.Controller->State == DmControllerEnded);
            CHECK(uart->Consumer.Preparation == NULL);
            CHECK(g_driver.Requests == requests && g_driver.PinRequests == pinRequests);
            CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK);
            CHECK(g_driver.Requests == requests && g_driver.PinRequests == pinRequests);
            CHECK(Rp1ChildResourcesDestroy(&outside) == OS_EOK);
        }

        // Both controllers end before the UART gives back what it holds, so
        // the driver is not asked, and the records are freed before the
        // children. The rp1 driver restores its clocks and pins itself.
        CHECK(Rp1BusDestroy(bus) == OS_EOK);
        CHECK(g_driver.Requests == requests && g_driver.PinRequests == pinRequests);
        CHECK(g_driver.Stops[CLOCK_UART] == 0 && g_driver.Restores == 0);
        CHECK(g_owners == NULL && g_controllers == NULL);
        CHECK(!g_dependencyLockHeld && g_busLocks == 0);
        g_driver.Applied[14] = g_driver.Applied[15] = 0;
    }
    printf("RP1 bus destroy with a working clock block and GPIO block: passed\n");
}

/******************************************************************************
 * The request gate: a child request marks its child busy and runs without the
 * bus lock (DmConsumerRequestBegin and DmConsumerRequestEnd).
 *****************************************************************************/

static struct __Bus* g_gateBus;
static unsigned int  g_gateServed;
static unsigned int  g_gateEnded;

// The MAC is served while the UART's request waits for the rp1 driver. The
// UART stays busy, and its job holds the operation lock of the clock block,
// but neither the dependency lock nor a bus lock.
static void
__GateServeMac(void)
{
    struct DeviceFirmwareNodeRequest request = { 0 };

    CHECK(DmConsumerIsBusy(&g_gateBus->Uart.Consumer));
    CHECK(!g_setAsideDependencyLock && g_setAsideBusLocks == 0 && g_setAsideOperationLockCount == 1);
    CHECK(g_rp1ChildBusOperations.Control(&g_gateBus->Mac, DRIVER, OSIOCTLREQUEST_FIRMWARE_NODE,
        &request, sizeof(request)) == OS_EOK);
    CHECK(!DmConsumerIsBusy(&g_gateBus->Mac.Consumer));
    g_gateServed++;
}

// Ends the request that another job started for the UART.
static void
__GateEndUart(void)
{
    CHECK(DmConsumerIsBusy(&g_gateBus->Uart.Consumer));
    DmConsumerRequestEnd(&g_gateBus->Uart.Consumer, &g_gateBus->Bus.Lock, &g_gateBus->Bus.Idle);
    g_gateEnded++;
}

// Like __GateEndUart, after the stop of the runtime has started.
static void
__GateEndUartWhileStopping(void)
{
    usched_mtx_lock(&g_gateBus->Bus.Lock);
    g_gateBus->Bus.State = Rp1BusStopping;
    usched_mtx_unlock(&g_gateBus->Bus.Lock);
    __GateEndUart();
}

// Starts a request for the UART as another job would.
static void
__GateStartUart(void)
{
    CHECK(DmConsumerRequestBegin(&g_gateBus->Uart.Consumer, &g_gateBus->Bus.Lock, &g_gateBus->Bus.Idle,
        __Rp1CheckBus, &g_gateBus->Uart) == OS_EOK);
}

static void
__TestRequestGate(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus            bus;
    struct DmDmaDescription dma;
    struct DeviceClockRequest bad = { .Index = 0, .Reserved = 1 };
    uint64_t                rate = 0;
    unsigned int            waits;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    g_gateBus = &bus;
    g_gateServed = g_gateEnded = 0;

    // The driver calls of a prepare run with the UART busy and the bus lock
    // free, and the MAC is served meanwhile.
    g_duringDriverCall = __GateServeMac;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_gateServed == 1 && g_duringDriverCall == NULL);
    CHECK(!DmConsumerIsBusy(&bus.Uart.Consumer) && DmConsumerIsPrepared(&bus.Uart.Consumer));

    // A second request for a busy UART waits, and runs once the first ended.
    __GateStartUart();
    waits = g_idleWaits;
    g_onIdleWait = __GateEndUart;
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_EOK && rate == UART_RATE);
    CHECK(g_idleWaits == waits + 1 && g_gateEnded == 1 && g_onIdleWait == NULL);
    CHECK(!DmConsumerIsBusy(&bus.Uart.Consumer));

    // DMA preparation does not wait for a busy child: it answers OS_EBUSY
    // and the registry gives the lease back. Once the child is idle it is granted.
    g_dmaRoutesAllowed = 1;
    __GateStartUart();
    CHECK(g_rp1ChildBusOperations.PrepareDma(&bus.Uart, DRIVER, &dma) == OS_EBUSY);
    __GateEndUart();
    CHECK(g_rp1ChildBusOperations.PrepareDma(&bus.Uart, DRIVER, &dma) == OS_EOK);
    g_dmaRoutesAllowed = 0;

    // With a lease held, the stop is refused and the clock keeps running.
    g_dmaLeaseDevice = bus.Uart.DeviceId;
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EBUSY);
    CHECK(DmConsumerIsPrepared(&bus.Uart.Consumer) && g_driver.Running[CLOCK_UART]);
    g_dmaLeaseDevice = UUID_INVALID;

    // A request woken after the stop of the runtime started is refused, and
    // the UART stays idle.
    __GateStartUart();
    g_onIdleWait = __GateEndUartWhileStopping;
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_EBUSY);
    CHECK(g_idleWaits == waits + 2 && !DmConsumerIsBusy(&bus.Uart.Consumer));
    bus.Bus.State = Rp1BusRunning;

    // The UART is idle again after a request that failed.
    CHECK(__Request(&bus.Uart, DRIVER, OSIOCTLREQUEST_CLOCK_RATE, &bad, sizeof(bad)) == OS_EINVALPARAMS);
    CHECK(!DmConsumerIsBusy(&bus.Uart.Consumer));
    CHECK(__Stage(&bus.Uart, OTHER, DeviceStop) == OS_EPERMISSIONS && !DmConsumerIsBusy(&bus.Uart.Consumer));
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK && !DmConsumerIsBusy(&bus.Uart.Consumer));

    // The removal of the runtime waits for a running request, also when the
    // child holds nothing else.
    __GateStartUart();
    usched_mtx_lock(&bus.Bus.Lock);
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EBUSY && bus.Bus.State == Rp1BusRunning);
    usched_mtx_unlock(&bus.Bus.Lock);
    __GateEndUart();

    // A DMA lease keeps the runtime as well. The bus asks the registry with
    // the bus lock held.
    g_dmaLeaseDevice = bus.Mac.DeviceId;
    usched_mtx_lock(&bus.Bus.Lock);
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EBUSY && bus.Bus.State == Rp1BusRunning);
    g_dmaLeaseDevice = UUID_INVALID;
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EOK);
    usched_mtx_unlock(&bus.Bus.Lock);
    bus.Bus.State = Rp1BusRunning;
    __EndBus(&bus);
    printf("RP1 request gate: passed\n");
}

// The DMA host of the RP1 children (__Rp1BusDescribeDma). Every child DMAs
// through the RP1 PCI function, so all children name that function, by its
// registry ID, as their DMA host. They are one recovery group, and a stop of
// it reaches no other function of the PCI host, whose root is device 9 here
// (PciHostGetRootDeviceId above). A function without a registry ID yet gives
// no route.
static void
__TestDmaHost(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus            bus;
    struct DmDmaDescription uart;
    struct DmDmaDescription mac;

    __BuildBus(&bus, nodes);
    g_dmaRoutesAllowed = 1;
    CHECK(g_rp1ChildBusOperations.DescribeDma(&bus.Uart, &uart) == OS_EOK);
    CHECK(g_rp1ChildBusOperations.DescribeDma(&bus.Mac, &mac) == OS_EOK);
    CHECK(uart.HostId == bus.Parent.DeviceId && mac.HostId == bus.Parent.DeviceId);
    CHECK(uart.HostId != PciHostGetRootDeviceId(bus.Parent.Host));

    // The refused description is left as it was.
    bus.Parent.DeviceId = UUID_INVALID;
    CHECK(g_rp1ChildBusOperations.DescribeDma(&bus.Uart, &uart) == OS_EBUSY);
    CHECK(uart.HostId == 5);
    g_dmaRoutesAllowed = 0;
}

// The RP1 bus answers a firmware node request with a depth the same way as
// the platform bus: depth 1 describes the MAC and its PHY, the one node below
// it in the bundled trees, and a depth above the limit is refused.
static void
__TestFirmwareNodeDepth(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus                        bus;
    struct DeviceFirmwareNodeRequest    request = { .Depth = 1 };
    struct DeviceFirmwareTreeHeader     header;
    struct DeviceFirmwareTreeNodeHeader record;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(g_rp1ChildBusOperations.Control(&bus.Mac, DRIVER, OSIOCTLREQUEST_FIRMWARE_NODE,
        &request, sizeof(request)) == OS_EOK);
    CHECK(request.Count == request.Length && request.Length <= DEVICE_FIRMWARE_NODE_CHUNK_SIZE);
    memcpy(&header, &request.Data[0], sizeof(header));
    CHECK(header.Version == DEVICE_FIRMWARE_TREE_VERSION && header.Length == request.Length);
    CHECK(header.Depth == 1 && header.NodeCount == 2);
    memcpy(&record, &request.Data[sizeof(header)], sizeof(record));
    CHECK(record.Parent == DEVICE_FIRMWARE_NODE_NO_PARENT && record.Depth == 0);
    CHECK(!strcmp((const char*)&request.Data[sizeof(header) + sizeof(record)], "ethernet@100000"));

    request = (struct DeviceFirmwareNodeRequest) { .Depth = DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1 };
    CHECK(g_rp1ChildBusOperations.Control(&bus.Mac, DRIVER, OSIOCTLREQUEST_FIRMWARE_NODE,
        &request, sizeof(request)) == OS_EINVALPARAMS);
    __EndBus(&bus);
    printf("RP1 firmware node depth: passed\n");
}

// Asks for the firmware node of a child, with every data byte set, so a byte
// that the answer did not write is seen.
static oserr_t
__ReadFirmwareNode(
    _In_  struct Rp1Child*                  child,
    _In_  uint32_t                          depth,
    _In_  uint32_t                          offset,
    _In_  size_t                            length,
    _Out_ struct DeviceFirmwareNodeRequest* request)
{
    memset(request, 0, sizeof(*request));
    request->Depth = depth;
    request->Offset = offset;
    memset(&request->Data[0], 0xa5, sizeof(request->Data));
    return g_rp1ChildBusOperations.Control(child, DRIVER, OSIOCTLREQUEST_FIRMWARE_NODE, request, length);
}

// What a child gets of the firmware tree: its own node and the nodes below
// it, in every state of the bus that takes requests. No child is prepared.
static void
__TestFirmwareNodeRequest(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus                        bus;
    struct DeviceFirmwareNodeRequest    request;
    struct DeviceFirmwareTreeHeader     header;
    struct DeviceFirmwareTreeNodeHeader record;
    enum Rp1BusState                    state;
    unsigned int                        errors;
    uint32_t                            length;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(!DmConsumerIsPrepared(&bus.Mac.Consumer));

    // The deepest set of the MAC holds its PHY and no node beside it, and
    // starts with the MAC. The UART gets its own node.
    CHECK(__ReadFirmwareNode(&bus.Mac, DEVICE_FIRMWARE_NODE_MAX_DEPTH, 0, sizeof(request), &request) == OS_EOK);
    memcpy(&header, &request.Data[0], sizeof(header));
    CHECK(header.NodeCount == 2);
    CHECK(__ReadFirmwareNode(&bus.Uart, 1, 0, sizeof(request), &request) == OS_EOK);
    memcpy(&header, &request.Data[0], sizeof(header));
    memcpy(&record, &request.Data[sizeof(header)], sizeof(record));
    CHECK(header.NodeCount == 1 && record.Parent == DEVICE_FIRMWARE_NODE_NO_PARENT);
    CHECK(!strcmp((const char*)&request.Data[sizeof(header) + sizeof(record)], bus.Uart.Firmware.Name));

    // The rest of the buffer is cleared behind a short window.
    length = request.Length;
    CHECK(__ReadFirmwareNode(&bus.Uart, 1, length - 4, sizeof(request), &request) == OS_EOK && request.Count == 4);
    for (uint32_t i = 4; i < sizeof(request.Data); i++) {
        CHECK(request.Data[i] == 0);
    }

    // A buffer of another size and an offset past the end are refused, and
    // each refusal is logged.
    errors = g_errorLines;
    CHECK(__ReadFirmwareNode(&bus.Uart, 0, 0, sizeof(request) - 1, &request) == OS_EINVALPARAMS);
    CHECK(g_errorLines >= errors + 1);
    CHECK(__ReadFirmwareNode(&bus.Uart, 1, length + 1, sizeof(request), &request) == OS_EINVALPARAMS);

    // The node is only read, so it is answered while the removal of the bus is
    // prepared. A bus whose stop has started takes no request.
    state = bus.Bus.State;
    bus.Bus.State = Rp1BusRemoving;
    CHECK(__ReadFirmwareNode(&bus.Mac, 0, 0, sizeof(request), &request) == OS_EOK);
    bus.Bus.State = Rp1BusStopping;
    CHECK(__ReadFirmwareNode(&bus.Mac, 0, 0, sizeof(request), &request) == OS_EBUSY);
    bus.Bus.State = state;
    __EndBus(&bus);
    printf("RP1 firmware node request: passed\n");
}

// The RP1 bus answers a connections request the same way as the platform bus.
// No child of the bundled trees names an I2C controller, so each has no
// connection, which is no error. The answer changes nothing, so it is given
// while the removal of the bus is prepared, as for the firmware node.
static void
__TestConnectionsRequest(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus                    bus;
    struct DeviceConnectionsRequest request;
    enum Rp1BusState                state;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    CHECK(!DmConsumerIsPrepared(&bus.Mac.Consumer));
    request = (struct DeviceConnectionsRequest) {
        .Version = DEVICE_CONNECTIONS_VERSION,
        .Index = DEVICE_CONNECTIONS_DEVICE,
        .ConnectionCount = 7
    };
    CHECK(g_rp1ChildBusOperations.Control(&bus.Mac, DRIVER, OSIOCTLREQUEST_DEVICE_CONNECTIONS,
        &request, sizeof(request)) == OS_EOK);
    CHECK(request.ConnectionCount == 0 && request.InterruptCount == 0);
    CHECK(request.Connection.Kind == DeviceConnectionNone);
    request.Index = 0;
    CHECK(g_rp1ChildBusOperations.Control(&bus.Mac, DRIVER, OSIOCTLREQUEST_DEVICE_CONNECTIONS,
        &request, sizeof(request)) == OS_ENOENT);

    request.Index = DEVICE_CONNECTIONS_DEVICE;
    state = bus.Bus.State;
    bus.Bus.State = Rp1BusRemoving;
    CHECK(g_rp1ChildBusOperations.Control(&bus.Mac, DRIVER, OSIOCTLREQUEST_DEVICE_CONNECTIONS,
        &request, sizeof(request)) == OS_EOK);
    bus.Bus.State = state;
    __EndBus(&bus);
    printf("RP1 connections request: passed\n");
}

/*
 * The cleanup after a driver whose process ended (__Rp1BusDriverLost in
 * bus/rp1/child.c). The device manager calls it once per child, with no lock
 * held, after every request of the driver has returned and its DMA lease is
 * released.
 */

// Runs DriverLost as the device manager does: through the operations of the
// bus, with no lock held before and none left held after.
static void
__LostRun(
    _In_ struct Rp1Child* child)
{
    CHECK(g_rp1ChildBusOperations.DriverLost != NULL);
    CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_operationLockCount == 0);
    g_lostConsumer = &child->Consumer;
    g_rp1ChildBusOperations.DriverLost(child);
    g_lostConsumer = NULL;
    CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_operationLockCount == 0);
    CHECK(!DmConsumerIsBusy(&child->Consumer));
}

// Prepares the UART for the driver and gives it the two reserved sources 25
// and 26 of a linked runtime, as two reservations of the driver leave them.
// The next closes answer first and second.
static void
__LostPrepareUart(
    _InOut_ struct __Bus* bus,
    _In_    oserr_t       first,
    _In_    oserr_t       second)
{
    CHECK(__Stage(&bus->Uart, DRIVER, DevicePrepare) == OS_EOK);
    bus->Bus.Runtime = &bus->Runtime;
    bus->Uart.Firmware.InterruptCount = 2;
    bus->Uart.Firmware.Interrupts[0].Number = 25;
    bus->Uart.Firmware.Interrupts[1].Number = 26;
    for (unsigned int i = 0; i < 2; i++) {
        bus->Runtime.Sources[25 + i] = (struct Rp1Source) {
            .Allocation = 901 + i, .Owner = &bus->Uart, .Principal = DRIVER, .State = Rp1SourceProgrammed
        };
    }
    memset(&g_sourceRelease, 0, sizeof(g_sourceRelease));
    g_sourceRelease.Allowed = 1;
    g_sourceRelease.Answers[0] = first;
    g_sourceRelease.Answers[1] = second;
}

// Ends the request that another job started for the UART. The cleanup has
// not touched the UART yet: it waits for this request.
static void
__LostEndUart(void)
{
    CHECK(DmConsumerIsPrepared(&g_gateBus->Uart.Consumer));
    CHECK(Rp1RuntimeChildHoldsSource(&g_gateBus->Uart) && g_sourceRelease.Closes == 0);
    __GateEndUart();
}

static void
__TestDriverLost(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus bus;
    unsigned int errors;
    unsigned int waits;
    unsigned int stops;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);

    // Both sources are released with the process that reserved them:
    // delivery stops in the RP1, then the kernel attachment is closed. The
    // kernel has removed the group of the first one with the ended process
    // (OS_ENOENT), which counts as released. Then the clock and the pins go
    // back, and the supply choices of the driver end.
    __LostPrepareUart(&bus, OS_ENOENT, OS_EOK);
    bus.Uart.Consumer.SupplyManaged = 1U;
    bus.Uart.Consumer.SupplyPrincipal = DRIVER;
    errors = g_errorLines;
    __LostRun(&bus.Uart);
    CHECK(g_sourceRelease.Disables == 2 && g_sourceRelease.Closes == 2);
    CHECK(g_sourceRelease.Allocations[0] == 901 && g_sourceRelease.Allocations[1] == 902);
    CHECK(!Rp1RuntimeChildHoldsSource(&bus.Uart));
    CHECK(bus.Uart.Consumer.SupplyManaged == 0 && bus.Uart.Consumer.SupplyPrincipal == UUID_INVALID);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Stops[CLOCK_UART] == 1 && !g_driver.Running[CLOCK_UART]);
    CHECK(g_errorLines == errors);

    // A source whose close fails stays with the UART, and that is logged.
    // The next source is released anyway. The clock and the pins stay,
    // because an interrupt still uses the UART.
    __LostPrepareUart(&bus, OS_EBUSY, OS_EOK);
    errors = g_errorLines;
    __LostRun(&bus.Uart);
    CHECK(g_sourceRelease.Closes == 2);
    CHECK(bus.Runtime.Sources[25].Owner == &bus.Uart && bus.Runtime.Sources[25].Allocation == 901);
    CHECK(bus.Runtime.Sources[26].Owner == NULL);
    CHECK(DmConsumerIsPrepared(&bus.Uart.Consumer) && g_driver.Running[CLOCK_UART]);
    CHECK(g_errorLines > errors);
    g_sourceRelease.Answers[2] = OS_EOK;
    __LostRun(&bus.Uart);
    CHECK(g_sourceRelease.Closes == 3 && !Rp1RuntimeChildHoldsSource(&bus.Uart));
    __CheckUnchanged(&bus, &bus.Uart);

    // The cleanup goes through the request gate: a request of the UART that
    // still runs is waited for, and the cleanup runs after it.
    __LostPrepareUart(&bus, OS_EOK, OS_EOK);
    g_gateBus = &bus;
    g_gateEnded = 0;
    __GateStartUart();
    waits = g_idleWaits;
    g_onIdleWait = __LostEndUart;
    __LostRun(&bus.Uart);
    CHECK(g_idleWaits == waits + 1 && g_gateEnded == 1 && g_onIdleWait == NULL);
    CHECK(g_sourceRelease.Closes == 2 && !Rp1RuntimeChildHoldsSource(&bus.Uart));
    __CheckUnchanged(&bus, &bus.Uart);

    // Should a DMA lease be left, the clock and the pins stay, as DMA
    // may still need them, and that is logged.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    g_dmaLeaseDevice = bus.Uart.DeviceId;
    errors = g_errorLines;
    __LostRun(&bus.Uart);
    CHECK(DmConsumerIsPrepared(&bus.Uart.Consumer) && g_errorLines > errors);
    g_dmaLeaseDevice = UUID_INVALID;
    __LostRun(&bus.Uart);
    __CheckUnchanged(&bus, &bus.Uart);
    g_sourceRelease.Allowed = 0;
    bus.Uart.Firmware.InterruptCount = 0;
    bus.Bus.Runtime = NULL;

    // The driver of the clock block ended while the UART holds a clock. The
    // controller ends at once and keeps its record until the UART gives the
    // clock back. No request goes to the ended driver then.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    __LostRun(&bus.Clock);
    CHECK(bus.Clock.Consumer.Controller != NULL && bus.Clock.Consumer.Controller->State == DmControllerEnded);
    CHECK(bus.Clock.Consumer.Preparation == NULL);
    stops = g_driver.Stops[CLOCK_UART];
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    CHECK(g_driver.Stops[CLOCK_UART] == stops && g_driver.Running[CLOCK_UART]);
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(bus.Clock.Firmware.NodeOffset));
    // The plan of the clock block holds only fixed entries, so its preparation
    // holds nothing that DMA or an interrupt could need. A lease keeps neither
    // a stop nor the cleanup after a lost driver from ending it.
    g_dmaLeaseDevice = bus.Clock.DeviceId;
    CHECK(__Stage(&bus.Clock, DRIVER, DevicePrepare) == OS_EOK && DmConsumerIsPrepared(&bus.Clock.Consumer));
    CHECK(__Stage(&bus.Clock, DRIVER, DeviceStop) == OS_EOK && bus.Clock.Consumer.Preparation == NULL);
    CHECK(__Stage(&bus.Clock, DRIVER, DevicePrepare) == OS_EOK);
    errors = g_errorLines;
    __LostRun(&bus.Clock);
    CHECK(bus.Clock.Consumer.Preparation == NULL && g_errorLines == errors);
    g_dmaLeaseDevice = UUID_INVALID;

    // The clock block keeps nothing of its driver, so the end of the bus
    // only stops it again as the real driver would have. The clock was
    // left running by the ended driver.
    g_driver.Running[CLOCK_UART] = 0;
    __EndBus(&bus);
    printf("RP1 cleanup after a lost driver: passed\n");
}

// A variant of the tree names one more line on the UART: "test-gpios", line
// 9 of the GPIO block, active low (rp1-serial-test.sh makes it). The UART
// then waits for the GPIO kind of the block, not only for its pin states,
// is a GPIO user of the block while it is prepared, and its driver sets the
// line through the RP1 bus.
static void
__TestGpioLine(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus                 bus;
    struct DeviceGpioLineRequest request = {
        .Version = DEVICE_GPIO_LINE_VERSION,
        .Operation = DeviceGpioLineOutput,
        .Level = DEVICE_GPIO_LINE_ASSERTED,
        .Property = "test-gpios"
    };
    struct DmPublicationGroup    group = { 0 };
    struct DmController*         gpio;
    uint32_t                     users;

    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    CHECK(bus.Uart.Consumer.PlanCount != 0);
    CHECK(bus.Uart.Consumer.Plan[bus.Uart.Consumer.PlanCount - 1].Kind == FdtPlatformGpio);
    __PublishBus(&bus, &group);
    __EnableClocks(&bus);

    // The pin states alone do not release the UART.
    CHECK(__Stage(&bus.Gpio, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(bus.Uart.Consumer.Binding == DmConsumerBindingAllowed);
    __RunJobs();
    gpio = bus.Gpio.Consumer.Controller;
    users = gpio->GpioUsers;

    // Nothing is set before the UART is prepared. Then the line is set, with
    // its active-low flag applied, and read back.
    CHECK(__Request(&bus.Uart, DRIVER, OSIOCTLREQUEST_GPIO_LINE, &request, sizeof(request)) == OS_EBUSY);
    CHECK(g_gpioCalls == 0);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK && gpio->GpioUsers == users + 1);
    CHECK(__Request(&bus.Uart, DRIVER, OSIOCTLREQUEST_GPIO_LINE, &request, sizeof(request)) == OS_EOK);
    CHECK(g_gpioOutputs[9] && g_gpioLevels[9] == 0 && g_gpioCalls == 1);
    request.Operation = DeviceGpioLineGetLevel;
    request.Level = 0;
    g_gpioLevels[9] = 1;
    CHECK(__Request(&bus.Uart, DRIVER, OSIOCTLREQUEST_GPIO_LINE, &request, sizeof(request)) == OS_EOK);
    CHECK(request.Level == DEVICE_GPIO_LINE_RELEASED);
    CHECK(__Request(&bus.Uart, OTHER, OSIOCTLREQUEST_GPIO_LINE, &request, sizeof(request)) == OS_EPERMISSIONS);

    // The stop and the cleanup after the driver ended give the use back.
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK && gpio->GpioUsers == users);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK && gpio->GpioUsers == users + 1);
    __LostRun(&bus.Uart);
    CHECK(gpio->GpioUsers == users);
    __EndBus(&bus);
    printf("RP1 GPIO line: passed\n");
}

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    struct __SerialNodes nodes = { 0 };
    FILE*                file;
    long                 length;
    void*                blob;

    CHECK(argc == 2 || (argc == 3 && !strcmp(argv[2], "line")));
    file = fopen(argv[1], "rb");
    CHECK(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    CHECK(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    CHECK(FdtTreeCreate(blob, (size_t)length, &nodes.Tree) == OS_EOK);
    CHECK(FdtWalkResources(nodes.Tree, __Find, &nodes) == OS_EOK);
    CHECK(nodes.Uart != NULL && nodes.Clock != NULL && nodes.Gpio != NULL && nodes.Pins != NULL);
    CHECK(nodes.Mac != NULL && nodes.SecondUart != NULL && nodes.SecondUart->Disabled);
    DmDependencyInitialize();

    // The bundled trees mark the port as disabled. The firmware enables it
    // when config.txt loads the uart0-pi5 overlay. Until then deviced
    // refuses to decode it, which is the reason the overlay is needed.
    CHECK(nodes.Uart->Disabled);
    __TestDisabledNode(&nodes);
    ((struct FdtResources*)nodes.Uart)->Disabled = 0;

    if (argc == 3) {
        __TestGpioLine(&nodes);
        FdtTreeRelease(nodes.Tree);
        free(blob);
        return 0;
    }

    __TestPrepareAndStop(&nodes);
    __TestRequestGate(&nodes);
    __TestDmaHost(&nodes);
    __TestFirmwareNodeDepth(&nodes);
    __TestFirmwareNodeRequest(&nodes);
    __TestConnectionsRequest(&nodes);
    __TestDriverLost(&nodes);
    __TestFailedPinRequests(&nodes);
    __TestFailedDriver(&nodes);
    __TestFirmwareVariants(&nodes);
    __TestSharedClock(&nodes);
    __TestControllerRequests(&nodes);
    __TestGpioControllerRequests(&nodes);
    __TestWaitingRelease(&nodes);
    __TestWaitingDuringPublication(&nodes);
    __TestWaitingWhileShuttingDown(&nodes);
    __TestUsbControllers(&nodes);
    __TestCrossBusWaitingRelease(&nodes);
    __TestRemoval(&nodes);
    __TestDestroy(&nodes);

    FdtTreeRelease(nodes.Tree);
    free(blob);
    printf("RP1 UART setup: %s passed\n", argv[1]);
    return 0;
}
