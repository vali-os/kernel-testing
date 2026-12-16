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
 * tree: the clock block as a clock controller, the pin state owner
 * (bus/rp1/pins.c), the stage requests of an RP1 child that reach them
 * through the dependency layer (bus/rp1/child-resources.c), the children
 * that wait for an owner (bus/rp1/publish.c and waiting.c), and the removal
 * of a bus whose clock block works as a controller (bus/rp1/rp1.c and
 * runtime.c). RP1 UART0 (serial@30000), its clock block, its GPIO block and
 * the Ethernet MAC become children of a modelled RP1 bus.
 *
 * The clock block is served by a fake rp1 driver, which stands in for the
 * request layer of the controller (dependency/controller/calls.c). The
 * register order of the real driver is tested in testing/rp1_clocks_test.c.
 * The GPIO block's register ranges are plain memory, and every write is
 * logged.
 *
 * The cases check the pin registers after DevicePrepare, the clock requests
 * to the driver, the restore on DeviceStop and after a failed write or a
 * failed driver request, the clock rate answer, the process checks, the
 * interrupt source rule, the refusal of firmware descriptions the setup does
 * not support, the controller requests of the clock block, the release of
 * the children that waited for it, and the end of its controller when the
 * clock block or the bus goes away.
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
#include "../../services/deviced/firmware/bindings/controllers.c"
#include "../../services/deviced/firmware/bindings/gpio.c"
#include "../../services/deviced/core/io.c"
#include "../../services/deviced/dependency/owners.c"
#include "../../services/deviced/dependency/consumer/plan.c"
#include "../../services/deviced/dependency/consumer/prepare.c"
#include "../../services/deviced/dependency/consumer/clock.c"
#include "../../services/deviced/dependency/consumer/supply.c"
#include "../../services/deviced/dependency/consumer/waiting.c"
#include "../../services/deviced/dependency/controller/controller.c"
#include "../../services/deviced/dependency/controller/clock-owner.c"
#include "../../services/deviced/bus/rp1/steps.c"
#include "../../services/deviced/bus/rp1/pins.c"
#include "../../services/deviced/bus/rp1/ethernet.c"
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

// Register ranges by DeviceIo_t ID: 2 for the GPIO control range and 3 for
// the pad range. Nothing maps the clock block any more, so ID 1 is unused.
#define CLOCKS 0
#define GPIO   1
#define PADS   2
#define RANGE_WORDS (0x10038 / 4)

// Process IDs of the driver and of another process.
#define DRIVER 1
#define OTHER  2

// Register steps per line of a pin state: the pad, then the control
// register (pins.c).
#define PIN_STEPS_PER_LINE 2U

// The clocks a UART names: clk_uart, then the phase output of the SYS PLL.
#define CLOCK_SYS_PHASE 6U
#define CLOCK_SYS       12U
#define CLOCK_UART      15U
#define CLOCK_ETH       16U
#define CLOCK_ETH_TSU   29U
#define UART_RATE       50000000U
#define PHASE_RATE      100000000U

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

#define WRITE_LOG_SIZE 64

static uint32_t g_registers[3][RANGE_WORDS];
static uint32_t g_original[3][RANGE_WORDS];
static unsigned int g_ios;
static unsigned int g_writes;
static unsigned int g_failWrite;
static unsigned int g_failRelease;
// The write with this number reports success but does not land, so its
// readback differs.
static unsigned int g_dropWrite;
static struct {
    uint32_t Range;
    uint32_t Offset;
    uint32_t Value;
} g_writeLog[WRITE_LOG_SIZE];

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

oserr_t
DeviceIoCreateMemory(
    _Out_ DeviceIo_t* io,
    _In_  uintptr_t   base,
    _In_  size_t      length)
{
    // Only the GPIO block is mapped. deviced writes no clock register.
    CHECK(base == 2 || base == 3);
    *io = (DeviceIo_t) { .Id = base, .Type = DeviceIoMemoryBased };
    io->Access.Memory.Length = length;
    g_ios++;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* io)
{
    io->Access.Memory.VirtualBase = 1;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* io)
{
    if (g_failRelease) {
        g_failRelease--;
        return OS_EBUSY;
    }
    io->Access.Memory.VirtualBase = 0;
    return OS_EOK;
}

oserr_t
DeviceIoDestroy(
    _InOut_ DeviceIo_t* io)
{
    (void)io;
    g_ios--;
    return OS_EOK;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      width)
{
    CHECK(width == 4 && offset < io->Access.Memory.Length && io->Access.Memory.VirtualBase == 1);
    return g_registers[io->Id - 1][offset / 4];
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      width)
{
    CHECK(width == 4 && offset < io->Access.Memory.Length && io->Access.Memory.VirtualBase == 1);
    if (g_writes < WRITE_LOG_SIZE) {
        g_writeLog[g_writes].Range = (uint32_t)io->Id - 1U;
        g_writeLog[g_writes].Offset = (uint32_t)offset;
        g_writeLog[g_writes].Value = (uint32_t)value;
    }
    g_writes++;
    if (g_writes != g_dropWrite) {
        g_registers[io->Id - 1][offset / 4] = (uint32_t)value;
    }
    return g_writes == g_failWrite ? OS_EUNKNOWN : OS_EOK;
}

static int
__TestSleep(
    _In_  const struct timespec* interval,
    _Out_ struct timespec*       remaining)
{
    (void)interval;
    (void)remaining;
    return 0;
}

/******************************************************************************
 * The fake rp1 driver.
 *****************************************************************************/

// The fake rp1 driver behind the controller of the clock block. It stands in
// for the request layer (dependency/controller/calls.c) and keeps its rules:
// a request for an ended controller is refused with OS_ENOTCONNECTED and is
// not sent, and a request to a driver that is gone ends the controller.
// Running is the state of each clock as the driver reports it. The read-only
// clocks 6 and 12 run from the start. GetEnabledStatus, StartStatus and
// RateStatus are the driver's answer for one clock, OS_EOK unless a case
// fails it. StopRequestWrites is g_writes when the last stop request came.
static struct {
    int          Running[32];
    uint64_t     Rates[32];
    oserr_t      GetEnabledStatus[32];
    oserr_t      StartStatus[32];
    oserr_t      RateStatus[32];
    int          Gone;
    unsigned int Requests;
    unsigned int GetEnabled[32];
    unsigned int Starts[32];
    unsigned int Stops[32];
    unsigned int RateReads[32];
    unsigned int StopRequestWrites;
} g_driver;

// The device ID of the clock block, which the controller sends its requests
// for, and the one DmDeviceGetDriver knows the driver of.
static uuid_t g_clockDeviceId;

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

// Sends one request to the fake driver, with the rules of calls.c. Returns
// OS_EOK when the driver handles the request.
static oserr_t
__DriverSend(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock)
{
    // Every request to a controller driver is made with the dependency lock
    // held, and the lock of the asking device's bus before it.
    CHECK(g_dependencyLockHeld);
    CHECK(clock < 32);
    if (controller->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }

    CHECK(controller->Target.DriverHandle == FAKE_DRIVER_HANDLE);
    CHECK(controller->Target.DeviceId == g_clockDeviceId);
    g_driver.Requests++;
    if (g_driver.Gone) {
        return DmControllerEndIfDriverLost(controller, OS_ECONNABORTED);
    }
    return OS_EOK;
}

oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled)
{
    oserr_t status = __DriverSend(controller, clock);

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
    oserr_t status = __DriverSend(controller, clock);

    if (status != OS_EOK) {
        return status;
    }

    if (!enabled) {
        g_driver.Stops[clock]++;
        g_driver.StopRequestWrites = g_writes;
        g_driver.Running[clock] = 0;
        return OS_EOK;
    }

    g_driver.Starts[clock]++;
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
    oserr_t status = __DriverSend(controller, clock);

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

// The RP1 bus accepts only the clock kind, so no device here works as a GPIO
// controller or as the way to the firmware.
struct DmController* DmGpioFindController(uint32_t gpioNode) { (void)gpioNode; return NULL; }
struct DmController* DmFirmwareFindController(void) { return NULL; }

// The registry knows the fake rp1 driver as the driver of the clock block.
// deviced asks with the bus lock and the dependency lock held.
oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    CHECK(g_dependencyLockHeld && g_busLocks == 1);
    if (deviceId != g_clockDeviceId || principal != DRIVER) {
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
    bus->Clock.Firmware.RegisterCount = 1;
    bus->Clock.Firmware.Registers[0] = (struct FdtRp1Range) { .Base = 1, .Length = sizeof(g_registers[0]) };
    bus->Gpio.Firmware.RegisterCount = 3;
    bus->Gpio.Firmware.Registers[0] = (struct FdtRp1Range) { .Base = 2, .Length = sizeof(g_registers[1]) };
    bus->Gpio.Firmware.Registers[2] = (struct FdtRp1Range) { .Base = 3, .Length = sizeof(g_registers[2]) };
    g_clockDeviceId = bus->Clock.DeviceId;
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

static int
__Waits(
    _In_ struct Rp1Child* child)
{
    int waits;

    DmDependencyLock();
    waits = DmConsumerWaitingCheck(&child->Consumer, DmWaitingLogNone);
    DmDependencyUnlock();
    return waits;
}

// Gives the children their dependency records and registers the pin state
// owner, as Rp1BusCreate does. The plan of the UART is decoded here, so a
// case that changes "pinctrl-0" or enables a node does so before this call.
static void
__CollectBus(
    _InOut_ struct __Bus* bus)
{
    for (struct Rp1Child* child = bus->Bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    CHECK(Rp1PinsRegister(&bus->Bus) == OS_EOK && bus->Bus.Pins != NULL);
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

static void
__StartBus(
    _InOut_ struct __Bus* bus)
{
    __CollectBus(bus);
    __EnableClocks(bus);
}

// Ends a bus whose children have stopped: the rp1 driver gives its
// controller back and stops the clock block, and the pin state owner goes
// with the register mappings it kept. Nothing may be left afterwards.
static void
__EndBus(
    _InOut_ struct __Bus* bus)
{
    if (bus->Clock.Consumer.Controller != NULL) {
        CHECK(__Controller(&bus->Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    }
    CHECK(bus->Clock.Consumer.Controller == NULL && !__Registered(bus->Clock.Firmware.NodeOffset));
    CHECK(__Stage(&bus->Clock, DRIVER, DeviceStop) == OS_EOK);
    for (struct Rp1Child* child = bus->Bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(Rp1PinsRemove(&bus->Bus) == OS_EOK && bus->Bus.Pins == NULL);
    CHECK(g_ios == 0 && g_owners == NULL && g_controllers == NULL);
    CHECK(!g_dependencyLockHeld && g_busLocks == 0 && g_jobCount == 0);
}

// Register values after the firmware reset RP1, with other bits set so the
// test sees that the setup keeps them: GPIO 14 to 17 without a function,
// overridden outputs and disabled output drivers.
static void
__ResetRegisters(void)
{
    memset(g_registers, 0, sizeof(g_registers));
    for (uint32_t pin = RP1_GPIO_UART0_FIRST; pin <= RP1_GPIO_UART0_LAST; pin++) {
        g_registers[GPIO][RP1_GPIO_CTRL(0U, pin) / 4] = 0x1fU | RP1_GPIO_CTRL_OEOVER_ENABLE | 0x30000U;
        g_registers[PADS][RP1_PADS_GPIO(0U, pin) / 4] = RP1_PADS_OUTPUT_DISABLE | RP1_PADS_PULL_DOWN | 0x2U;
    }
    memcpy(g_original, g_registers, sizeof(g_original));
    g_writes = 0;
    g_failWrite = 0;
    g_dropWrite = 0;
}

// The device is not prepared, holds nothing, every register has the value
// the firmware left, and clk_uart is stopped again with no user left. The
// pin state owner keeps its mappings until __EndBus.
static void
__CheckUnchanged(
    _In_ struct __Bus*    bus,
    _In_ struct Rp1Child* uart)
{
    CHECK(uart->Consumer.Preparation == NULL && !DmConsumerIsPrepared(&uart->Consumer));
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));
    CHECK(!g_driver.Running[CLOCK_UART]);
    CHECK(DmDependencyUsers(bus->Clock.Firmware.NodeOffset) == 0);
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
    uint32_t     ctrl;
    uint32_t     pad;

    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    CHECK(Rp1SerialIsDevice(&bus.Uart) && !Rp1SerialIsDevice(&bus.Clock));

    // No clock rate before prepare, and no prepare without a process.
    CHECK(__AskClockRate(&bus.Uart, DRIVER, 0, &rate) == OS_EBUSY);
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, DRIVER) == OS_EBUSY);
    CHECK(__Stage(&bus.Uart, UUID_INVALID, DevicePrepare) == OS_EPERMISSIONS);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStart) == OS_EBUSY);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_ios == 0 && g_driver.Requests == 0);

    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&bus.Uart.Consumer, DRIVER) && g_ios == 2);

    // clk_uart: the driver is asked whether it runs, and started once. The
    // phase output runs already and is only asked about.
    CHECK(g_driver.GetEnabled[CLOCK_UART] == 1 && g_driver.Starts[CLOCK_UART] == 1);
    CHECK(g_driver.GetEnabled[CLOCK_SYS_PHASE] == 1 && g_driver.Starts[CLOCK_SYS_PHASE] == 0);
    CHECK(g_driver.Running[CLOCK_UART] && g_driver.Requests == 3);
    CHECK(DmDependencyUsers(bus.Clock.Firmware.NodeOffset) == 2);

    // GPIO 14 (TX, no bias) and 15 (RX, pull-up): pad first, then function
    // 4 with the overrides back to the function. Other bits stay.
    CHECK(g_writes == PIN_STEPS_PER_LINE * 2U);
    CHECK(g_writeLog[0].Range == PADS && g_writeLog[0].Offset == RP1_PADS_GPIO(0U, 14U));
    CHECK(g_writeLog[1].Range == GPIO && g_writeLog[1].Offset == RP1_GPIO_CTRL(0U, 14U));
    CHECK(g_writeLog[2].Range == PADS && g_writeLog[2].Offset == RP1_PADS_GPIO(0U, 15U));
    CHECK(g_writeLog[3].Range == GPIO && g_writeLog[3].Offset == RP1_GPIO_CTRL(0U, 15U));
    pad = g_registers[PADS][RP1_PADS_GPIO(0U, 14U) / 4];
    CHECK(pad == (RP1_PADS_INPUT_ENABLE | RP1_PADS_PULL_NONE | 0x2U));
    pad = g_registers[PADS][RP1_PADS_GPIO(0U, 15U) / 4];
    CHECK(pad == (RP1_PADS_INPUT_ENABLE | RP1_PADS_PULL_UP | 0x2U));
    ctrl = g_registers[GPIO][RP1_GPIO_CTRL(0U, 14U) / 4];
    CHECK(ctrl == (RP1_GPIO_CTRL_FUNCSEL_UART0 | 0x30000U));
    CHECK(g_registers[GPIO][RP1_GPIO_CTRL(0U, 16U) / 4] == g_original[GPIO][RP1_GPIO_CTRL(0U, 16U) / 4]);

    // A second prepare is a no-op.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK && g_writes == 4 && g_driver.Requests == 3);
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
    // Other children have no clock rate here.
    CHECK(__AskClockRate(&bus.Clock, DRIVER, 0, &rate) == OS_ENOTSUPPORTED);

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
    CHECK(DmConsumerIsPrepared(&bus.Uart.Consumer) && g_writes == 4 && g_driver.Stops[CLOCK_UART] == 0);
    bus.Runtime.Sources[25].Owner = NULL;

    // During removal, prepare and start are refused, stop still works.
    bus.Bus.State = Rp1BusRemoving;
    CHECK(Rp1ChildRequirePrepared(&bus.Uart, DRIVER) == OS_EBUSY);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStart) == OS_EBUSY);

    // Stop puts every register back and stops clk_uart. The owner keeps its
    // mappings.
    bus.Bus.Runtime = NULL;
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_ios == 2 && g_driver.Stops[CLOCK_UART] == 1 && g_driver.Stops[CLOCK_SYS_PHASE] == 0);

    // Stop restored in reverse order: the pins first, the clock last.
    CHECK(g_writes == 8 && g_driver.StopRequestWrites == 8);
    CHECK(g_writeLog[4].Range == GPIO && g_writeLog[4].Offset == RP1_GPIO_CTRL(0U, 15U));
    CHECK(g_writeLog[7].Range == PADS && g_writeLog[7].Offset == RP1_PADS_GPIO(0U, 14U));
    bus.Bus.State = Rp1BusRunning;

    // A failed unmap keeps the owner's record for a retry. The owner is
    // unregistered by then, and the second call finishes the removal.
    g_failRelease = 1;
    CHECK(Rp1PinsRemove(&bus.Bus) == OS_EBUSY && bus.Bus.Pins != NULL);
    CHECK(Rp1PinsRemove(&bus.Bus) == OS_EOK && bus.Bus.Pins == NULL);
    __EndBus(&bus);
    printf("RP1 UART prepare and stop: passed\n");
}

static void
__TestFailedWrites(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus bus;
    unsigned int failure;

    // A failed write at any step undoes every step before it, including the
    // failed one, stops the clock again and leaves no mapping behind.
    for (failure = 1; failure <= PIN_STEPS_PER_LINE * 2U; failure++) {
        __BuildBus(&bus, nodes);
        __StartBus(&bus);
        __ResetRegisters();
        g_failWrite = failure;
        CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EUNKNOWN);
        __CheckUnchanged(&bus, &bus.Uart);
        CHECK(g_driver.Stops[CLOCK_UART] == 1);
        __EndBus(&bus);
    }

    // A write whose readback differs counts as failed too. The pad write of
    // GPIO 15 (step 3) is the one that does not land.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    g_dropWrite = 3;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EUNKNOWN);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);

    // An RP1 that is not C0 (here the chip ID of B0) is refused before
    // anything is mapped or asked.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    bus.Bus.ChipId = 0x10001927;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_ios == 0 && g_driver.Requests == 0);
    __EndBus(&bus);
    printf("RP1 UART failed writes: passed\n");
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
    __ResetRegisters();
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
    CHECK(g_driver.Starts[CLOCK_UART] == 1 && g_driver.Stops[CLOCK_UART] == 0 && g_writes == 0);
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

    // The driver is gone. The first request ends the controller, the
    // prepare fails, and the ended record, which nobody uses, is freed with
    // the request. The UART waits for a clock owner again.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    g_driver.Gone = 1;
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ECONNABORTED);
    CHECK(g_driver.Requests == 1 && bus.Uart.Consumer.Preparation == NULL);
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(bus.Clock.Firmware.NodeOffset));
    CHECK(__Waits(&bus.Uart));
    g_driver.Gone = 0;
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
    struct FdtResources  rxEntry;
    struct FdtResources* flowEntry;
    struct FdtResources  savedFlowEntry;
    struct __Bus         bus;
    uint8_t              groups[8];
    uint32_t             length;
    const char           names[] = "apb_pclk\0uartclk";

    // Locate the RX entry of the TX/RX group to change its properties.
    memset(&rxEntry, 0, sizeof(rxEntry));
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

    // Clock names in another order. Refused before anything is mapped or
    // asked.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    memcpy(uartProperties, uart->View.Properties, uart->View.PropertyCount * sizeof(*uartProperties));
    __SetProperty(uart, uartProperties, "clock-names", names, sizeof(names));
    uart->ClockNames = (const uint8_t*)names;
    uart->ClockNamesLength = sizeof(names);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_ios == 0 && g_driver.Requests == 0);
    *uart = savedUart;

    // Another function on the RX line. The clock that was started for the
    // device is stopped again when its pin state is refused.
    memcpy(entryProperties, entry->View.Properties, entry->View.PropertyCount * sizeof(*entryProperties));
    __SetProperty(entry, entryProperties, "function", "uart1", 6);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Starts[CLOCK_UART] == 1 && g_driver.Stops[CLOCK_UART] == 1);
    *entry = savedEntry;

    // A line outside UART0, and a name that is not gpio<number>.
    memcpy(entryProperties, entry->View.Properties, entry->View.PropertyCount * sizeof(*entryProperties));
    __SetProperty(entry, entryProperties, "pins", "gpio20", 7);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __SetProperty(entry, entryProperties, "pins", "gpio1x", 7);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __SetProperty(entry, entryProperties, "pins", "gpio015", 8);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);

    // The GPIO function works on any RP1 line, here GPIO 37, which is pin 3
    // of bank 2 (the Compute Module 5 Ethernet PHY interrupt line). A line
    // past GPIO 53 does not exist.
    __SetProperty(entry, entryProperties, "function", "gpio", 5);
    __SetProperty(entry, entryProperties, "pins", "gpio54", 7);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);
    __SetProperty(entry, entryProperties, "pins", "gpio37", 7);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK((g_registers[GPIO][RP1_GPIO_CTRL(2U, 3U) / 4] & RP1_GPIO_CTRL_FUNCSEL_MASK) == RP1_GPIO_CTRL_FUNCSEL_GPIO);
    CHECK(g_registers[PADS][RP1_PADS_GPIO(2U, 3U) / 4] & RP1_PADS_INPUT_ENABLE);
    CHECK((g_registers[GPIO][RP1_GPIO_CTRL(0U, 14U) / 4] & RP1_GPIO_CTRL_FUNCSEL_MASK) ==
        RP1_GPIO_CTRL_FUNCSEL_UART0);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    __SetProperty(entry, entryProperties, "function", "uart0", 6);

    // TX named twice, and two biases on one entry.
    __SetProperty(entry, entryProperties, "pins", "gpio14", 7);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EINVALPARAMS);
    __SetProperty(entry, entryProperties, "pins", "gpio15", 7);
    __SetProperty(entry, entryProperties, "bias-disable", "", 0);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EINVALPARAMS);
    __CheckUnchanged(&bus, &bus.Uart);
    *entry = savedEntry;
    __EndBus(&bus);

    // Two groups, as the overlay names with its ctsrts option: all four
    // lines get the UART function, CTS with a pull-up.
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
    __ResetRegisters();
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_writes == PIN_STEPS_PER_LINE * 4U);
    for (uint32_t pin = RP1_GPIO_UART0_FIRST; pin <= RP1_GPIO_UART0_LAST; pin++) {
        CHECK((g_registers[GPIO][RP1_GPIO_CTRL(0U, pin) / 4] & RP1_GPIO_CTRL_FUNCSEL_MASK) ==
            RP1_GPIO_CTRL_FUNCSEL_UART0);
    }
    CHECK((g_registers[PADS][RP1_PADS_GPIO(0U, 16U) / 4] & RP1_PADS_PULL_MASK) == RP1_PADS_PULL_UP);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);

    // A line that both groups name is refused: the second pin state cannot
    // take a line the first one has set. The first state and the clock are
    // given back.
    memcpy(entryProperties, flowEntry->View.Properties,
        flowEntry->View.PropertyCount * sizeof(*entryProperties));
    __SetProperty(flowEntry, entryProperties, "pins", "gpio15", 7);
    __ResetRegisters();
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EINVALPARAMS);
    __CheckUnchanged(&bus, &bus.Uart);
    *flowEntry = savedFlowEntry;
    __EndBus(&bus);

    // The same group twice is one pin state with two users. It is applied
    // once and restored once.
    memcpy(&groups[4], groups, 4);
    __SetProperty(uart, uartProperties, "pinctrl-0", groups, sizeof(groups));
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_writes == PIN_STEPS_PER_LINE * 2U);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    CHECK(g_writes == 2U * PIN_STEPS_PER_LINE * 2U);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);

    // Without a pin state only the clock is started, and nothing is mapped.
    uart->View.PropertyCount = 0;
    for (uint32_t i = 0; i < savedUart.View.PropertyCount; i++) {
        if (strncmp(savedUart.View.Properties[i].Name, "pinctrl-", 8) != 0) {
            uartProperties[uart->View.PropertyCount++] = savedUart.View.Properties[i];
        }
    }
    uart->View.Properties = uartProperties;
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_writes == 0 && g_ios == 0 && g_driver.Running[CLOCK_UART]);
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    __CheckUnchanged(&bus, &bus.Uart);
    __EndBus(&bus);
    *uart = savedUart;

    // A GPIO block whose pad range ends just before the pad of GPIO 15 (RX)
    // is refused after the clock was started, and the clock is stopped
    // again. The range must reach the highest line of the pin state.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    bus.Gpio.Firmware.Registers[2].Length = RP1_PADS_GPIO(0U, 15U);
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EINVALPARAMS);
    __CheckUnchanged(&bus, &bus.Uart);
    CHECK(g_driver.Stops[CLOCK_UART] == 1);
    __EndBus(&bus);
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
    __ResetRegisters();

    // Both share clk_uart. The first UART has the driver start it, and the
    // second one only joins: the driver is not asked again.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.GetEnabled[CLOCK_UART] == 1 && g_driver.Starts[CLOCK_UART] == 1);
    CHECK(__Stage(&second, OTHER, DevicePrepare) == OS_EOK);
    CHECK(g_driver.GetEnabled[CLOCK_UART] == 1 && g_driver.Starts[CLOCK_UART] == 1);
    CHECK(g_writes == PIN_STEPS_PER_LINE * 2U && g_ios == 2);
    CHECK(DmDependencyUsers(bus.Clock.Firmware.NodeOffset) == 4);
    CHECK(__AskClockRate(&second, OTHER, 0, &rate) == OS_EOK && rate == UART_RATE);

    // When the first UART stops, its pins go back, and the clock keeps
    // running for the second one.
    CHECK(__Stage(&bus.Uart, DRIVER, DeviceStop) == OS_EOK);
    CHECK(g_writes == 2U * PIN_STEPS_PER_LINE * 2U);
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
    __ResetRegisters();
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
    __ResetRegisters();
    clockNode = bus.Clock.Firmware.NodeOffset;

    // Without a clock owner the UART waits, and its prepare fails before
    // anything is mapped.
    CHECK(__Waits(&bus.Uart) && !__Waits(&bus.Clock) && !__Waits(&bus.Gpio));
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_ENOTSUPPORTED);
    __CheckUnchanged(&bus, &bus.Uart);

    // The clock block must be prepared by the process that enables it.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Stage(&bus.Clock, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Clock, OTHER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) ==
        OS_EPERMISSIONS);

    // Only the clock kind is accepted on the RP1 bus, alone or with others.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_FIRMWARE) == OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) ==
        OS_ENOTSUPPORTED);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, 0) == OS_EINVALPARAMS);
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
    // stays. Another process cannot disable it.
    CHECK(__Stage(&bus.Uart, DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Registered(clockNode) && bus.Clock.Consumer.Controller != NULL);
    CHECK(__Controller(&bus.Clock, OTHER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) ==
        OS_EPERMISSIONS);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_GPIO) ==
        OS_ENOTSUPPORTED);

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
__TestWaitingRelease(
    _In_ struct __SerialNodes* nodes)
{
    struct DmPublicationGroup group = { 0 };
    struct __Bus              bus;

    __BuildBus(&bus, nodes);
    __CollectBus(&bus);
    for (struct Rp1Child* child = bus.Bus.Children; child != NULL; child = child->Next) {
        child->DeviceId = UUID_INVALID;
    }
    g_publishedCount = 0;
    g_boundCount = 0;

    // Without a clock owner, the UART and the Ethernet MAC are published
    // without a driver. The clock block and the GPIO block are bound with
    // the rest of the group.
    CHECK(Rp1BusPublish(&bus.Bus, &bus.Parent, &group) == OS_EOK && g_publishedCount == 4);
    CHECK(bus.Uart.Binding == Rp1ChildBindingWaiting && !__BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Binding == Rp1ChildBindingWaiting && !__BindingAllowed(bus.Mac.DeviceId));
    CHECK(bus.Clock.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Clock.DeviceId));
    CHECK(bus.Gpio.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Gpio.DeviceId));

    // The rp1 driver binds to the clock block and enables it. A job that
    // could not be queued leaves both children waiting.
    g_clockDeviceId = bus.Clock.DeviceId;
    g_jobsFail = 1;
    __EnableClocks(&bus);
    g_jobsFail = 0;
    CHECK(bus.Uart.Binding == Rp1ChildBindingWaiting && bus.Mac.Binding == Rp1ChildBindingWaiting);
    CHECK(g_jobCount == 0 && g_boundCount == 0);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);

    // The next enable releases them. The answer to the enable comes first:
    // the children are bound by the jobs, not inside the request.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(bus.Uart.Binding == Rp1ChildBindingAllowed && bus.Mac.Binding == Rp1ChildBindingAllowed);
    CHECK(g_jobCount == 2 && g_boundCount == 0);
    __RunJobs();
    CHECK(g_boundCount == 2 && g_bound[0] == bus.Uart.DeviceId && g_bound[1] == bus.Mac.DeviceId);

    // A later enable on the bus releases nobody twice.
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(g_jobCount == 0 && g_boundCount == 2);

    // Published again while the clock owner is registered, nothing waits.
    for (struct Rp1Child* child = bus.Bus.Children; child != NULL; child = child->Next) {
        child->DeviceId = UUID_INVALID;
    }
    CHECK(Rp1BusPublish(&bus.Bus, &bus.Parent, &group) == OS_EOK && g_publishedCount == 8);
    CHECK(bus.Uart.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Uart.DeviceId));
    CHECK(bus.Mac.Binding == Rp1ChildBindingAllowed && __BindingAllowed(bus.Mac.DeviceId));
    __EndBus(&bus);
    printf("RP1 children waiting for the clock block: passed\n");
}

static void
__TestRemoval(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus    bus;
    struct Rp1Bus   other;
    struct Rp1Child outside;
    uint64_t        rate;
    unsigned int    requests;

    // A UART of another bus uses the clock block of this one.
    __BuildBus(&bus, nodes);
    __StartBus(&bus);
    __ResetRegisters();
    other = (struct Rp1Bus) {
        .Host = &bus.Host, .Parent = &bus.Parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0
    };
    memset(&outside, 0, sizeof(outside));
    outside.Bus = &other;
    outside.DeviceId = 40;
    __SetFirmware(&outside, nodes->Uart);
    CHECK(Rp1ChildDependenciesCollect(&outside) == OS_EOK);
    CHECK(__Stage(&outside, DRIVER, DevicePrepare) == OS_EOK && g_driver.Running[CLOCK_UART]);

    // The bus cannot be removed while the controller has a user, and the
    // driver cannot disable it.
    CHECK(Rp1ChildControllerInUse(&bus.Clock) && !Rp1ChildControllerInUse(&bus.Uart));
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EBUSY && bus.Bus.State == Rp1BusRunning);
    CHECK(__Controller(&bus.Clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK);
    CHECK(!Rp1ChildControllerInUse(&bus.Clock));
    CHECK(Rp1RuntimePrepareRemoval(&bus.Bus) == OS_EOK);

    // The registry removes the clock block while the UART holds clk_uart.
    // The controller ends, so the UART's requests get an answer at once and
    // nothing more is sent to the driver.
    CHECK(__Stage(&outside, DRIVER, DevicePrepare) == OS_EOK);
    atomic_store(&bus.Bus.HostBusReferences, 1);
    g_rp1ChildBusOperations.Release(&bus.Clock);
    CHECK(atomic_load(&bus.Bus.HostBusReferences) == 0 && !g_dependencyLockHeld && g_busLocks == 0);
    CHECK(bus.Clock.Consumer.Controller != NULL && bus.Clock.Consumer.Controller->State == DmControllerEnded);
    requests = g_driver.Requests;
    CHECK(__AskClockRate(&outside, DRIVER, 0, &rate) == OS_ENOTCONNECTED && g_driver.Requests == requests);

    // The ended controller still counts as in use, until the UART stops.
    // The stop sends nothing, and the record is freed with it.
    CHECK(Rp1ChildControllerInUse(&bus.Clock));
    CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK && g_driver.Requests == requests);
    CHECK(bus.Clock.Consumer.Controller == NULL && !__Registered(bus.Clock.Firmware.NodeOffset));
    CHECK(!Rp1ChildControllerInUse(&bus.Clock));
    CHECK(Rp1ChildResourcesDestroy(&outside) == OS_EOK);
    __EndBus(&bus);
    printf("RP1 clock block removal: passed\n");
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
    child->Bus = bus;
    child->Next = next;
    return child;
}

static void
__TestDestroy(
    _In_ struct __SerialNodes* nodes)
{
    struct __Bus     model;
    struct Rp1Bus*   bus;
    struct Rp1Child* uart;
    struct Rp1Child* clock;
    struct Rp1Bus    other;
    struct Rp1Child  outside;
    unsigned int     requests;

    for (int outsideUser = 0; outsideUser <= 1; outsideUser++) {
        // A bus that Rp1BusDestroy can free, with the UART, the clock block
        // and the GPIO block. The rp1 driver enables the clock block, and the
        // UART driver prepares its UART and never stops it.
        __BuildBus(&model, nodes);
        __ResetRegisters();
        bus = calloc(1, sizeof(struct Rp1Bus));
        CHECK(bus != NULL);
        *bus = model.Bus;
        bus->Children = __HeapChild(&model.Gpio, bus, NULL);
        clock = __HeapChild(&model.Clock, bus, bus->Children);
        uart = __HeapChild(&model.Uart, bus, clock);
        bus->Children = uart;
        uart->DeviceId = 30;
        clock->DeviceId = g_clockDeviceId;
        for (struct Rp1Child* child = bus->Children; child != NULL; child = child->Next) {
            CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
        }
        CHECK(Rp1PinsRegister(bus) == OS_EOK);
        CHECK(__Stage(clock, DRIVER, DevicePrepare) == OS_EOK);
        CHECK(__Controller(clock, DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
        CHECK(__Stage(uart, DRIVER, DevicePrepare) == OS_EOK && g_driver.Running[CLOCK_UART]);

        // In the second round a UART of another bus holds clk_uart as well.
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
        if (outsideUser) {
            // The controller ends before the UART gives back clk_uart, so
            // the driver is not asked. The bus is kept for the other user.
            CHECK(Rp1BusDestroy(bus) == OS_EBUSY);
            CHECK(clock->Consumer.Controller != NULL && clock->Consumer.Controller->State == DmControllerEnded);
            CHECK(uart->Consumer.Preparation == NULL && g_driver.Requests == requests);
            CHECK(__Stage(&outside, DRIVER, DeviceStop) == OS_EOK && g_driver.Requests == requests);
            CHECK(Rp1ChildResourcesDestroy(&outside) == OS_EOK);
        }

        // The controller ends before the UART gives back clk_uart, so the
        // driver is not asked, and the record is freed before the children.
        CHECK(Rp1BusDestroy(bus) == OS_EOK);
        CHECK(g_driver.Requests == requests && g_driver.Stops[CLOCK_UART] == 0);
        CHECK(g_owners == NULL && g_controllers == NULL && g_ios == 0);
        CHECK(!g_dependencyLockHeld && g_busLocks == 0);
    }
    printf("RP1 bus destroy with a working clock block: passed\n");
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
    __TestFailedWrites(&nodes);
    __TestFailedDriver(&nodes);
    __TestFirmwareVariants(&nodes);
    __TestSharedClock(&nodes);
    __TestControllerRequests(&nodes);
    __TestWaitingRelease(&nodes);
    __TestRemoval(&nodes);
    __TestDestroy(&nodes);

    FdtTreeRelease(nodes.Tree);
    free(blob);
    printf("RP1 UART setup: %s passed\n", argv[1]);
    return 0;
}
