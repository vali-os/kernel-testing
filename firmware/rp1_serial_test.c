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
#include "../../services/deviced/firmware/bindings/ethernet.c"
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
#include "../../services/deviced/dependency/consumer/phy-reset.c"
#include "../../services/deviced/dependency/consumer/requests.c"
#include "../../services/deviced/dependency/consumer/waiting.c"
#include "../../services/deviced/dependency/controller/controller.c"
#include "../../services/deviced/dependency/controller/clock-owner.c"
#include "../../services/deviced/dependency/controller/pins-owner.c"
#include "../../services/deviced/dependency/controller/switch-owner.c"
#include "../../services/deviced/dependency/controller/reset-owner.c"
#include "../../services/deviced/dependency/controller/power-domain-owner.c"
#include "../../services/deviced/dependency/controller/gpio.c"
#include "../../services/deviced/bus/rp1/serial.c"
// Rp1RuntimeChildHoldsSource is the real one, so the test reaches the source
// owner check through the same code as the service.
#include "../../services/deviced/bus/rp1/runtime-source.c"
#include "../../services/deviced/bus/rp1/child-resources.c"
#include "../../services/deviced/bus/rp1/child.c"
#include "../../services/deviced/bus/rp1/publish.c"
#include "../../services/deviced/bus/rp1/waiting.c"
#include "../../services/deviced/bus/rp1/runtime.c"
#include "../../services/deviced/bus/rp1/rp1.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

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

// The locks of this test: the dependency lock and the lock of each RP1 bus.
// The test runs on one thread. The lock calls check the lock order of
// dependency/owners.h: one bus lock first, then the dependency lock, and no
// bus lock while the dependency lock is held.
static int          g_dependencyLockHeld;
static unsigned int g_busLocks;

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    if (mutex == &g_dependencyLock) {
        CHECK(!g_dependencyLockHeld);
        g_dependencyLockHeld = 1;
        return;
    }
    CHECK(!g_dependencyLockHeld && g_busLocks == 0);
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
    CHECK(g_busLocks == 1);
    g_busLocks--;
}

// Set RP1_SERIAL_TEST_LOG in the environment to see deviced's log lines.
void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    (void)level;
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
    // Every request to a controller driver is made with the dependency lock
    // held, and the lock of the asking device's bus before it.
    CHECK(g_dependencyLockHeld);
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

// The GPIO line requests of the PHY reset are tested in ethernet_test.c. No
// case here pulses a reset line or asks for an ACPI interrupt route.
oserr_t
DmControllerGpioSetDirection(struct DmController* controller, uint32_t line, uint32_t direction, uint32_t value)
{
    (void)controller; (void)line; (void)direction; (void)value; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerGpioSetValue(struct DmController* controller, uint32_t line, uint32_t value)
{
    (void)controller; (void)line; (void)value; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerGpioGetValue(struct DmController* controller, uint32_t line, uint32_t* value)
{
    (void)controller; (void)line; (void)value; CHECK(0); return OS_ENOTSUPPORTED;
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
// and of the GPIO block. deviced asks with the bus lock and the dependency
// lock held.
oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    CHECK(g_dependencyLockHeld && g_busLocks == 1);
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
    CHECK(g_dependencyLockHeld && g_busLocks == 1);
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
uuid_t PciHostGetRootDeviceId(const PciHost_t* host) { (void)host; CHECK(0); return UUID_INVALID; }
uuid_t PciHostGetInterruptControllerId(const PciHost_t* host) { (void)host; CHECK(0); return UUID_INVALID; }
const struct PciHostIdentification* PciHostGetIdentification(const PciHost_t* host)
{ (void)host; CHECK(0); return NULL; }
oserr_t Rp1GetDmaDescription(const struct PciDevice* parent, uint32_t childNode, struct PciDmaDescription* description)
{ (void)parent; (void)childNode; (void)description; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t FdtEnumerateRp1Children(const struct FdtPciHost* host, const struct FdtRp1Range* ranges,
    uint32_t rangeCount, FdtRp1DeviceFn callback, void* context)
{ (void)host; (void)ranges; (void)rangeCount; (void)callback; (void)context; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DmDmaBeginHostStart(uuid_t host) { (void)host; CHECK(0); return OS_ENOTSUPPORTED; }
void DmDmaEndHostStart(void) { CHECK(0); }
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
oserr_t Rp1InterruptDisable(struct Rp1InterruptController* controller, unsigned int source)
{ (void)controller; (void)source; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1InterruptDestroy(struct Rp1InterruptController* controller) { (void)controller; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusAttach(const InterruptBusAttachRequest_t* request)
{ (void)request; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusStatus(uuid_t handle, uuid_t principal, uuid_t device)
{ (void)handle; (void)principal; (void)device; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusClose(uuid_t handle, uuid_t principal, uuid_t device)
{ (void)handle; (void)principal; (void)device; CHECK(0); return OS_ENOTSUPPORTED; }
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
    waits = Rp1WaitingCheck(child, DmWaitingLogNone);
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
    CHECK(Rp1SerialIsDevice(&bus.Uart) && !Rp1SerialIsDevice(&bus.Clock));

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
    // Other children have no plan, so they have no clock to name. The
    // answer is the one a platform device without that clock gets.
    CHECK(__AskClockRate(&bus.Clock, DRIVER, 0, &rate) == OS_ENOENT);

    // Interrupt reservations follow the preparing process.
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, DRIVER) == OS_EOK);
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, UUID_INVALID) == OS_EOK);
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, OTHER) == OS_EPERMISSIONS);
    CHECK(Rp1ChildRequirePrepared(&bus.Clock, OTHER) == OS_EOK);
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

    // Clock names in another order. Refused before any request.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    memcpy(uartProperties, uart->View.Properties, uart->View.PropertyCount * sizeof(*uartProperties));
    __SetProperty(uart, uartProperties, "clock-names", names, sizeof(names));
    uart->ClockNames = (const uint8_t*)names;
    uart->ClockNamesLength = sizeof(names);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Requests == 0 && g_driver.PinRequests == 0);
    *uart = savedUart;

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
    CHECK(bus.Uart.Binding == Rp1ChildBindingWaiting && !__BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Binding == Rp1ChildBindingWaiting && !__BindingAllowed(bus.Mac.DeviceId));
    CHECK(bus.Clock.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Clock.DeviceId));
    CHECK(bus.Gpio.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Gpio.DeviceId));

    // The clock block comes first. The UART still misses its pin state, and
    // the MAC the controller of its PHY reset line, so both keep waiting.
    __EnableClocks(&bus);
    CHECK(bus.Uart.Binding == Rp1ChildBindingWaiting && bus.Mac.Binding == Rp1ChildBindingWaiting);
    CHECK(g_jobCount == 0);

    // The GPIO block comes last and releases both. A job that could not be
    // queued leaves both children waiting.
    g_jobsFail = 1;
    __EnableGpio(&bus);
    g_jobsFail = 0;
    CHECK(bus.Uart.Binding == Rp1ChildBindingWaiting && bus.Mac.Binding == Rp1ChildBindingWaiting);
    CHECK(g_jobCount == 0 && g_boundCount == 0);
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE,
        DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EOK);

    // The next enable releases them. The answer to the enable comes first:
    // the children are bound by the jobs, not inside the request.
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(bus.Uart.Binding == Rp1ChildBindingAllowed && bus.Mac.Binding == Rp1ChildBindingAllowed);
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
    CHECK(bus.Uart.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Mac.DeviceId));
    __EndBus(&bus);

    // The other order: the GPIO block first leaves both children waiting for
    // their clocks, and the clock block releases them.
    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    __PublishBus(&bus, &group);
    __EnableGpio(&bus);
    CHECK(bus.Uart.Binding == Rp1ChildBindingWaiting && bus.Mac.Binding == Rp1ChildBindingWaiting);
    CHECK(g_jobCount == 0);
    __EnableClocks(&bus);
    CHECK(bus.Uart.Binding == Rp1ChildBindingAllowed && bus.Mac.Binding == Rp1ChildBindingAllowed);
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
    CHECK(bus.Uart.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Binding == Rp1ChildBindingWaiting && !__BindingAllowed(bus.Mac.DeviceId));
    CHECK(__Controller(&bus.Gpio, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(bus.Mac.Binding == Rp1ChildBindingAllowed && g_jobCount == 1);
    __RunJobs();
    CHECK(g_boundCount == 1 && g_bound[0] == bus.Mac.DeviceId);
    __EndBus(&bus);
    printf("RP1 children waiting for the clock block and the GPIO block: passed\n");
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

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    struct __SerialNodes nodes = { 0 };
    FILE*                file;
    long                 length;
    void*                blob;

    CHECK(argc == 2);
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

    __TestPrepareAndStop(&nodes);
    __TestFailedPinRequests(&nodes);
    __TestFailedDriver(&nodes);
    __TestFirmwareVariants(&nodes);
    __TestSharedClock(&nodes);
    __TestControllerRequests(&nodes);
    __TestGpioControllerRequests(&nodes);
    __TestWaitingRelease(&nodes);
    __TestCrossBusWaitingRelease(&nodes);
    __TestRemoval(&nodes);
    __TestDestroy(&nodes);

    FdtTreeRelease(nodes.Tree);
    free(blob);
    printf("RP1 UART setup: %s passed\n", argv[1]);
    return 0;
}
