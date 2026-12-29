/**
 * Host test of the dependency plans of the Ethernet MACs on the bundled
 * Raspberry Pi 4, Pi 5 and Compute Module 5 trees, and of the RP1 Ethernet
 * MAC as a child of the RP1 bus: its firmware node request, its prepare and
 * stop through the shared request handler (dependency/consumer/requests.c),
 * the GPIO line requests its driver sends for the reset line of its PHY, and
 * the wait for the owners of its plan (bus/rp1/waiting.c), the GPIO
 * controller of the reset line included.
 *
 * A fake rp1 driver serves the clock block and the GPIO block. It stands in
 * for the request layer of the controllers (dependency/controller/calls.c)
 * and logs the GPIO and pin requests in order.
 * The register work of the real driver is tested in
 * testing/rp1_clocks_test.c and testing/rp1_gpio_pins_test.c.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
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
#include "../../services/deviced/bus/rp1/waiting.c"
#include "../../librt/libddk/system/devices/clock.c"
#include "../../librt/libddk/system/devices/firmware-node.c"
// The GEM driver decodes its AXI settings from the node deviced hands out.
// Decoding the real Pi 5 node checks both sides together.
#include "../../modules/eth/rp1-gem/axi.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The lock calls of the dependency layer. The test runs on one thread. The
// dependency lock and the operation lock of the controller record are
// followed, for the fake rp1 driver below.
static int                g_dependencyLockHeld;
static struct usched_mtx* g_operationLockHeld;
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void
usched_mtx_lock(struct usched_mtx* mutex)
{
    for (struct DmController* controller = DmControllerNext(NULL); controller != NULL;
         controller = DmControllerNext(controller)) {
        if (&controller->OperationLock == mutex) {
            CHECK(!g_dependencyLockHeld && g_operationLockHeld == NULL);
            g_operationLockHeld = mutex;
            return;
        }
    }
    if (mutex == &g_dependencyLock) {
        CHECK(!g_dependencyLockHeld);
        g_dependencyLockHeld = 1;
    }
}
void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    if (mutex == g_operationLockHeld) {
        g_operationLockHeld = NULL;
        return;
    }
    if (mutex == &g_dependencyLock) {
        g_dependencyLockHeld = 0;
    }
}
// The device whose driver holds a DMA lease, or UUID_INVALID. The real count is in
// the registry (core/dma-device.c), which device_provider_test.c covers.
static uuid_t g_dmaLeaseDevice = UUID_INVALID;

int
DmDeviceDmaInUse(
    _In_ uuid_t deviceId)
{
    CHECK(!g_dependencyLockHeld && g_operationLockHeld == NULL);
    return deviceId != UUID_INVALID && deviceId == g_dmaLeaseDevice;
}

// The driver-loss rule of the RP1 bus reaches the release of the interrupt
// sources (Rp1RequestRules). The MAC reserves none here. rp1_serial_test.c covers
// the release, and rp1_runtime_test.c the sources themselves.
oserr_t Rp1InterruptEnable(struct Rp1InterruptController* controller, unsigned int source)
{ (void)controller; (void)source; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t Rp1InterruptDisable(struct Rp1InterruptController* controller, unsigned int source)
{ (void)controller; (void)source; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusAttach(const InterruptBusAttachRequest_t* request)
{ (void)request; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusStatus(uuid_t allocation, uuid_t principal, uuid_t device)
{ (void)allocation; (void)principal; (void)device; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceInterruptBusClose(uuid_t allocation, uuid_t principal, uuid_t device)
{ (void)allocation; (void)principal; (void)device; CHECK(0); return OS_ENOTSUPPORTED; }
uuid_t PciHostGetInterruptControllerId(const PciHost_t* host) { (void)host; CHECK(0); return UUID_INVALID; }

static struct Rp1Child* g_clientChild;
oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              device,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    CHECK(device == 42 && g_clientChild != NULL);
    return Rp1ChildResourceControl(g_clientChild, 1, request, buffer, length);
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    // Set ETHERNET_TEST_LOG in the environment to see deviced's log lines.
    (void)level;
    if (getenv("ETHERNET_TEST_LOG") == NULL) {
        return;
    }
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
}

// deviced maps no register of RP1 any more. The interrupt sources of the
// runtime are not started here.
oserr_t
DeviceIoCreateMemory(
    _Out_ DeviceIo_t* io,
    _In_  uintptr_t   base,
    _In_  size_t      length)
{
    (void)io; (void)base; (void)length; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t DeviceIoRelease(DeviceIo_t* io) { (void)io; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t DeviceIoDestroy(DeviceIo_t* io) { (void)io; CHECK(0); return OS_ENOTSUPPORTED; }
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

// The clocks of the MAC: pclk and hclk are clk_sys, then clk_eth_tsu and
// clk_eth.
#define CLOCK_SYS       12U
#define CLOCK_ETH       16U
#define CLOCK_ETH_TSU   29U
#define CLOCK_SYS_RATE  200000000U
#define CLOCK_ETH_RATE  125000000U
#define CLOCK_TSU_RATE  50000000U

// The device IDs of the clock block and of the GPIO block, the process of
// their driver and that driver's endpoint.
#define CLOCK_DEVICE       18
#define GPIO_DEVICE        13
#define FAKE_DRIVER        1
#define FAKE_DRIVER_HANDLE 77

// The PHY reset line of the bundled trees: active-low GPIO 32.
#define RESET_LINE     32U

// The lines of the RP1 GPIO block.
#define GPIO_LINES 54U

/**
 * @brief One GPIO or pin request of the fake rp1 driver, in the order they
 * came. Line is the GPIO line, and Value the level of a direction or value
 * request or the bias of an apply.
 */
enum __CallKind {
    CallDirection,
    CallValue,
    CallApply,
    CallRestore
};

struct __Call {
    enum __CallKind Kind;
    uint32_t        Line;
    uint32_t        Value;
};

#define CALL_LOG_SIZE 32

// The fake rp1 driver behind the controllers of the clock block and of the
// GPIO block. It stands in for the request layer
// (dependency/controller/calls.c), which refuses an ended controller without
// sending anything.
// Clock part: Running is the state of each clock as the driver reports it,
// and clk_sys runs from the start. GetEnabledStatus and StartStatus are the
// driver's answers for one clock, OS_EOK unless a case fails them.
// GPIO part: Applied tells which lines have a pin setting, Output and Level
// the state of each line after the GPIO requests. FailGpio names the GPIO
// line request, counted from 1 across the case, that answers FailStatus
// instead.
static struct {
    int           Running[32];
    uint64_t      Rates[32];
    oserr_t       GetEnabledStatus[32];
    oserr_t       StartStatus[32];
    unsigned int  GetEnabled[32];
    unsigned int  Starts[32];
    unsigned int  Stops[32];

    int           Applied[GPIO_LINES];
    int           Output[GPIO_LINES];
    uint32_t      Level[GPIO_LINES];
    unsigned int  GpioRequests;
    unsigned int  FailGpio;
    oserr_t       FailStatus;

    struct __Call Calls[CALL_LOG_SIZE];
    unsigned int  CallCount;
} g_driver;

static void
__DriverReset(void)
{
    memset(&g_driver, 0, sizeof(g_driver));
    g_driver.Running[CLOCK_SYS] = 1;
    g_driver.Rates[CLOCK_SYS] = CLOCK_SYS_RATE;
    g_driver.Rates[CLOCK_ETH] = CLOCK_ETH_RATE;
    g_driver.Rates[CLOCK_ETH_TSU] = CLOCK_TSU_RATE;
}

// Forgets the logged requests and the failures a case asked for. The state
// of the clocks and lines stays.
static void
__DriverClearLog(void)
{
    g_driver.CallCount = 0;
    g_driver.GpioRequests = 0;
    g_driver.FailGpio = 0;
    g_driver.FailStatus = OS_EOK;
}

static void
__DriverLog(
    _In_ enum __CallKind kind,
    _In_ uint32_t        line,
    _In_ uint32_t        value)
{
    CHECK(g_driver.CallCount < CALL_LOG_SIZE);
    g_driver.Calls[g_driver.CallCount++] = (struct __Call) { .Kind = kind, .Line = line, .Value = value };
}

// Tells whether request index of the log is the given one.
static int
__Logged(
    _In_ unsigned int    index,
    _In_ enum __CallKind kind,
    _In_ uint32_t        line,
    _In_ uint32_t        value)
{
    return index < g_driver.CallCount && g_driver.Calls[index].Kind == kind &&
        g_driver.Calls[index].Line == line && g_driver.Calls[index].Value == value;
}

// Sends one request to the fake driver, with the rules of calls.c. device is
// the block the request belongs to.
static oserr_t
__DriverSend(
    _In_ struct DmController* controller,
    _In_ uuid_t               device)
{
    // A request goes to the driver with the controller's operation lock held
    // and without the dependency lock.
    CHECK(!g_dependencyLockHeld && g_operationLockHeld == &controller->OperationLock);
    if (controller->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    CHECK(controller->Target.DriverHandle == FAKE_DRIVER_HANDLE && controller->Target.DeviceId == device);
    return OS_EOK;
}

oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled)
{
    oserr_t status = __DriverSend(controller, CLOCK_DEVICE);

    CHECK(clock < 32);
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
    oserr_t status = __DriverSend(controller, CLOCK_DEVICE);

    CHECK(clock < 32);
    if (status != OS_EOK) {
        return status;
    }
    if (!enabled) {
        g_driver.Stops[clock]++;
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
    oserr_t status = __DriverSend(controller, CLOCK_DEVICE);

    CHECK(clock < 32);
    if (status != OS_EOK) {
        return status;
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

// Reads the line of a pin name, "gpio" followed by its number.
static uint32_t
__PinLine(
    _In_ const char* pin)
{
    unsigned int line;
    char         rest;

    CHECK(sscanf(pin, "gpio%u%c", &line, &rest) == 1 && line < GPIO_LINES);
    return line;
}

oserr_t
DmControllerPinsApply(
    _In_ struct DmController* controller,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ uint32_t             bias)
{
    uint32_t line = __PinLine(pin);
    oserr_t  status = __DriverSend(controller, GPIO_DEVICE);

    if (status != OS_EOK) {
        return status;
    }
    __DriverLog(CallApply, line, bias);
    CHECK(!g_driver.Applied[line] && !strcmp(function, "gpio"));
    g_driver.Applied[line] = 1;
    return OS_EOK;
}

oserr_t
DmControllerPinsRestore(
    _In_ struct DmController* controller,
    _In_ const char*          pin)
{
    uint32_t line = __PinLine(pin);
    oserr_t  status = __DriverSend(controller, GPIO_DEVICE);

    if (status != OS_EOK) {
        return status;
    }
    __DriverLog(CallRestore, line, 0);
    CHECK(g_driver.Applied[line]);
    g_driver.Applied[line] = 0;
    return OS_EOK;
}

// Counts a GPIO line request, and answers the failure a case asked for.
static oserr_t
__GpioRequest(
    _In_ struct DmController* controller,
    _In_ enum __CallKind      kind,
    _In_ uint32_t             line,
    _In_ uint32_t             value)
{
    oserr_t status = __DriverSend(controller, GPIO_DEVICE);

    if (status != OS_EOK) {
        return status;
    }
    CHECK(line < GPIO_LINES);
    __DriverLog(kind, line, value);
    if (++g_driver.GpioRequests == g_driver.FailGpio) {
        return g_driver.FailStatus;
    }
    return OS_EOK;
}

oserr_t
DmControllerGpioSetDirection(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             direction,
    _In_ uint32_t             value)
{
    oserr_t status;

    CHECK(direction == DM_GPIO_OUTPUT);
    status = __GpioRequest(controller, CallDirection, line, value);
    if (status != OS_EOK) {
        return status;
    }
    g_driver.Output[line] = 1;
    g_driver.Level[line] = value;
    return OS_EOK;
}

oserr_t
DmControllerGpioSetValue(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             value)
{
    oserr_t status = __GpioRequest(controller, CallValue, line, value);

    if (status != OS_EOK) {
        return status;
    }
    // The GPIO contract refuses a level for a line that is no output.
    CHECK(g_driver.Output[line]);
    g_driver.Level[line] = value;
    return OS_EOK;
}

// deviced never reads the reset line, and no device here asks for an ACPI
// interrupt route.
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
// and of the GPIO block, and its manifest has no controller keys.
oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    if ((deviceId != CLOCK_DEVICE && deviceId != GPIO_DEVICE) || principal != FAKE_DRIVER) {
        return OS_EPERMISSIONS;
    }
    *driverHandle = FAKE_DRIVER_HANDLE;
    return OS_EOK;
}

oserr_t
DmDriverControllerManifest(
    _In_  uuid_t                           driverHandle,
    _Out_ struct DriverControllerManifest* manifest)
{
    CHECK(driverHandle == FAKE_DRIVER_HANDLE);
    memset(manifest, 0, sizeof(*manifest));
    return OS_EOK;
}

// The waiting case releases the MAC through Rp1WaitingRelease, which queues
// a job that binds it. The jobs are only counted, as rp1_serial_test.c runs
// them.
static unsigned int g_jobCount;
uuid_t usched_job_queue(usched_task_fn entry, void* argument) { (void)entry; (void)argument; return ++g_jobCount; }
oserr_t DmDeviceEnableDriverBinding(uuid_t deviceId) { (void)deviceId; CHECK(0); return OS_ENOTSUPPORTED; }

/** @brief Inventory nodes used to exercise the bundled Ethernet descriptions. */
struct __EthernetNodes {
    const struct FdtResources* Mac;
    const struct FdtResources* Clock;
    const struct FdtResources* Gpio;
    struct FdtTree* Tree;
};
static void
__Find(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __EthernetNodes*    found = context;
    const struct FdtResources* node = FdtTreeNode(found->Tree, nodes[depth].NodeOffset);
    if (FdtCompatible(&node->View, "brcm,bcm2711-genet-v5") ||
        FdtCompatible(&node->View, "raspberrypi,rp1-gem")) {
        found->Mac = node;
    }
    if (FdtCompatible(&node->View, "raspberrypi,rp1-clocks")) {
        found->Clock = node;
    }
    if (FdtCompatible(&node->View, "raspberrypi,rp1-gpio")) {
        found->Gpio = node;
    }
}

// Test modes, the second argument of the test: a Pi 4 tree (GENET), a Pi 5
// tree (RP1 GEM) and a Compute Module 5 tree (RP1 GEM, whose MAC also names
// the pin state of the PHY interrupt line).
#define TEST_MODE_PI4 0
#define TEST_MODE_PI5 1
#define TEST_MODE_CM5 2

static void
__Plan(
    _In_ struct __EthernetNodes* nodes,
    _In_ int                     mode)
{
    int rp1 = mode != TEST_MODE_PI4;
    struct FdtPlatformDependencies dependencies;
    size_t i;

    // The MAC's "phy-handle" gets no entry: the driver reads its PHY from its
    // own firmware node. The RP1 MAC has its four clocks, on the Compute
    // Module 5 also its pin state, and the reset line of its PHY. GENET on
    // the Pi 4 has none.
    CHECK(FdtPlatformLocalDependencies(nodes->Tree, nodes->Mac->NodeOffset, &dependencies) == OS_EOK);
    CHECK(dependencies.Count == (mode == TEST_MODE_CM5 ? 6U : (rp1 ? 5U : 0U)));
    // The PHY reset line of the RP1 MAC is a GPIO line entry of its plan,
    // the last entry: line 32 of the RP1 GPIO block, active low, named by
    // phy-reset-gpios of the MAC. The driver pulses it itself.
    for (i = 0; i + 1 < dependencies.Count; i++) {
        CHECK(dependencies.Entries[i].Kind != FdtPlatformGpio);
    }
    if (rp1) {
        const struct FdtPlatformDependency* line = &dependencies.Entries[dependencies.Count - 1];

        CHECK(line->Kind == FdtPlatformGpio && line->NodeOffset == nodes->Gpio->NodeOffset);
        CHECK(line->Arguments[0] == RESET_LINE && line->Arguments[1] == 1);
        CHECK(line->Consumer == nodes->Mac->NodeOffset && !strcmp(line->Property, "phy-reset-gpios"));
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

// A GEM child answers firmware node requests before DevicePrepare, and the
// driver finds its AXI settings in the answer. The Pi 5 tree sets both
// pipelines to 8 and asks for the AW2B fill.
static void
__FirmwareNodeRp1(
    _In_ struct Rp1Child* mac)
{
    struct DeviceFirmwareNodeRequest request = { .Depth = DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1 };
    DeviceFirmwareNode_t node;
    DeviceFirmwareTree_t tree;
    DeviceFirmwareTreeNode_t phy;
    Rp1GemAxi_t axi;
    uint64_t address;
    uint64_t size;
    uint32_t phandle;

    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_FIRMWARE_NODE, &request, sizeof(request)) == OS_EINVALPARAMS);
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_FIRMWARE_NODE, &request, 4) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareNodeRead(42, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeProperty(&node, "phy-mode", NULL) != NULL);
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EOK);
    CHECK(axi.Fields == (RP1_GEM_AXI_READ_PIPE | RP1_GEM_AXI_WRITE_PIPE | RP1_GEM_AXI_WRITE_FILL));
    CHECK(axi.ReadPipe == 8 && axi.WritePipe == 8);

    // With depth 1 the MAC's own node comes with its PHY, the one child of
    // the node, which phy-handle names. The PHY's address is its "reg".
    CHECK(DeviceFirmwareTreeRead(42, 1, &tree) == OS_EOK && tree.NodeCount == 2);
    CHECK(DeviceFirmwareNodeU32(&node, "phy-handle", &phandle) == OS_EOK);
    CHECK(DeviceFirmwareTreeFindPhandle(&tree, phandle, &phy) == OS_EOK);
    CHECK(phy.Index == 1 && phy.Parent == 0 && phy.Depth == 1 && !strcmp(phy.Name, "ethernet-phy@1"));
    CHECK(phy.Flags == (DEVICE_FIRMWARE_NODE_ENABLED | DEVICE_FIRMWARE_NODE_HAS_REG));
    CHECK(DeviceFirmwareNodeReg(&phy.Node, 0, &address, &size) == OS_EOK && address == 1 && size == 0);
    DeviceFirmwareTreeDestroy(&tree);
    DeviceFirmwareNodeDestroy(&node);
}

// Checks the requests of a prepared MAC while its bus shuts down. A request
// that sets something up is refused. A clock rate is only read, so it is
// still answered.
static void
__CheckShutdownRequests(
    _In_ struct Rp1Child* mac)
{
    struct DeviceClockRequest rate = { .Index = 0 };
    struct DeviceClockRequest minimum = { .Index = 0, .Rate = 1 };
    uint32_t                  reserved = 0;

    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_MIN_RATE, &minimum, sizeof(minimum)) == OS_EBUSY);
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_DEVICE_RESET, &reserved, sizeof(reserved)) == OS_EBUSY);
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &rate, sizeof(rate)) == OS_EOK);
    CHECK(rate.Rate == CLOCK_SYS_RATE);
}

// Checks the clock rate answers of a GEM child. Before DevicePrepare every
// request is refused as busy. After it, each clock reports the rate the rp1
// driver gives it: pclk and hclk are clk_sys, then clk_eth_tsu and clk_eth.
static void
__ClockRateRp1(
    _In_ struct Rp1Child* mac,
    _In_ int              prepared)
{
    static const uint64_t rates[] = { CLOCK_SYS_RATE, CLOCK_SYS_RATE, CLOCK_TSU_RATE, CLOCK_ETH_RATE };
    struct DeviceClockRequest request = { 0 };
    uint64_t rate = 0;

    if (!prepared) {
        CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EBUSY);
        CHECK(request.Rate == 0);
        return;
    }

    for (uint32_t index = 0; index < 4; index++) {
        request = (struct DeviceClockRequest) { .Index = index };
        CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EOK);
        CHECK(request.Rate == rates[index]);
    }
    CHECK(DeviceClockGetRate(42, 0, &rate) == OS_EOK && rate == CLOCK_SYS_RATE);

    request = (struct DeviceClockRequest) { .Index = 4 };
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_ENOENT);
    request = (struct DeviceClockRequest) { .Index = 0, .Reserved = 1 };
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EINVALPARAMS);
    request = (struct DeviceClockRequest) { .Index = 0, .Rate = 1 };
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EINVALPARAMS);
    request = (struct DeviceClockRequest) { .Index = 0 };
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, 8) == OS_EINVALPARAMS);
    // Only the process that prepared the MAC may ask.
    CHECK(Rp1ChildResourceControl(mac, 2, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EPERMISSIONS);
    CHECK(request.Rate == 0);
}

// A modelled RP1 bus with the three children the MAC cases use.
struct __Rp1Model {
    struct FdtPciHost Host;
    PciNativeHeader_t Header;
    struct PciDevice  Parent;
    struct Rp1Bus     Bus;
    struct Rp1Child   Mac;
    struct Rp1Child   Clock;
    struct Rp1Child   Gpio;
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

// Builds the bus and gives the children their dependency records, as
// Rp1BusCreate does. No owner is registered yet.
static void
__BuildRp1(
    _Out_ struct __Rp1Model*      model,
    _In_  struct __EthernetNodes* nodes)
{
    memset(model, 0, sizeof(*model));
    model->Host.Tree = nodes->Tree;
    model->Parent.Header = &model->Header;
    model->Bus = (struct Rp1Bus) {
        .Host = &model->Host, .Parent = &model->Parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0
    };
    model->Bus.Children = &model->Mac;
    model->Mac.Next = &model->Clock;
    model->Clock.Next = &model->Gpio;
    model->Mac.Bus = model->Clock.Bus = model->Gpio.Bus = &model->Bus;
    model->Mac.DeviceId = 42;
    model->Clock.DeviceId = CLOCK_DEVICE;
    model->Gpio.DeviceId = GPIO_DEVICE;
    __SetFirmware(&model->Mac, nodes->Mac);
    __SetFirmware(&model->Clock, nodes->Clock);
    __SetFirmware(&model->Gpio, nodes->Gpio);
    __DriverReset();
    for (struct Rp1Child* child = model->Bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    g_clientChild = &model->Mac;
}

static oserr_t
__Stage(
    _In_ struct Rp1Child*  child,
    _In_ uuid_t            principal,
    _In_ enum DeviceStage  stage)
{
    return Rp1ChildResourceControl(child, principal, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
}

static oserr_t
__Controller(
    _In_ struct Rp1Child*    child,
    _In_ enum OSIOCtlRequest request,
    _In_ uint32_t            kinds)
{
    struct DeviceControllerRequest body = { .Kinds = kinds };

    return Rp1ChildResourceControl(child, FAKE_DRIVER, request, &body, sizeof(body));
}

// The rp1 driver prepares a block and enables it as a controller of kinds,
// as modules/platform/rp1 does.
static void
__Enable(
    _InOut_ struct Rp1Child* block,
    _In_    uint32_t         kinds)
{
    CHECK(__Stage(block, FAKE_DRIVER, DevicePrepare) == OS_EOK);
    CHECK(__Controller(block, OSIOCTLREQUEST_CONTROLLER_ENABLE, kinds) == OS_EOK);
    CHECK(block->Consumer.Controller != NULL);
}

// The rp1 driver gives the controllers of both blocks back and stops them,
// and the children are destroyed. Nothing may be left afterwards.
static void
__EndRp1(
    _InOut_ struct __Rp1Model* model)
{
    if (model->Clock.Consumer.Controller != NULL) {
        CHECK(__Controller(&model->Clock, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    }
    if (model->Gpio.Consumer.Controller != NULL) {
        CHECK(__Controller(&model->Gpio, OSIOCTLREQUEST_CONTROLLER_DISABLE,
            model->Gpio.Consumer.Controller->Kinds) == OS_EOK);
    }
    CHECK(__Stage(&model->Clock, FAKE_DRIVER, DeviceStop) == OS_EOK);
    CHECK(__Stage(&model->Gpio, FAKE_DRIVER, DeviceStop) == OS_EOK);
    for (struct Rp1Child* child = model->Bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(g_owners == NULL && g_controllers == NULL && !g_dependencyLockHeld);
}

// The users of the GPIO lines of the GPIO block's controller.
static uint32_t
__GpioUsers(
    _In_ const struct Rp1Child* gpio)
{
    return gpio->Consumer.Controller != NULL ? gpio->Consumer.Controller->GpioUsers : 0;
}

// The MAC holds nothing: clk_eth and clk_eth_tsu are stopped again, the
// clock owner has no user, and the GPIO lines of the GPIO block have none.
static void
__CheckReleased(
    _In_ const struct __Rp1Model* model)
{
    const struct Rp1Child* mac = &model->Mac;

    CHECK(mac->Consumer.Preparation == NULL && !DmConsumerIsPrepared(&mac->Consumer));
    CHECK(!g_driver.Running[CLOCK_ETH] && !g_driver.Running[CLOCK_ETH_TSU] && g_driver.Running[CLOCK_SYS]);
    CHECK(DmDependencyUsers(model->Clock.Firmware.NodeOffset, FdtPlatformClock) == 0);
    CHECK(__GpioUsers(&model->Gpio) == 0);
}

// Asks the waiting check of the RP1 bus about the MAC (below).
static int __MacWaits(struct Rp1Child* mac);

// Sends one GPIO line request of the MAC's driver for its reset line,
// phy-reset-gpios of its own node, and checks the answer.
static void
__LineRequest(
    _In_ struct Rp1Child* mac,
    _In_ uint32_t         operation,
    _In_ uint32_t         level,
    _In_ oserr_t          expected)
{
    struct DeviceGpioLineRequest request = {
        .Version = DEVICE_GPIO_LINE_VERSION,
        .Operation = operation,
        .Level = level,
        .Property = "phy-reset-gpios"
    };

    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_GPIO_LINE, &request, sizeof(request)) == expected);
}

// Sends the two line requests of a reset pulse and checks what reached the
// fake driver from index on: line 32 becomes an output at the asserted level
// 0, and is then released to 1. deviced applies the active-low flag. The
// driver does the waits between the requests itself.
static void
__CheckPulse(
    _In_ struct Rp1Child* mac,
    _In_ unsigned int     index)
{
    __LineRequest(mac, DeviceGpioLineOutput, DEVICE_GPIO_LINE_ASSERTED, OS_EOK);
    __LineRequest(mac, DeviceGpioLineSetLevel, DEVICE_GPIO_LINE_RELEASED, OS_EOK);
    CHECK(g_driver.CallCount == index + 2U);
    CHECK(__Logged(index, CallDirection, RESET_LINE, 0));
    CHECK(__Logged(index + 1U, CallValue, RESET_LINE, 1));
    CHECK(g_driver.Output[RESET_LINE] && g_driver.Level[RESET_LINE] == 1);
}

static void
__PrepareRp1(
    _In_ struct __EthernetNodes* nodes)
{
    struct DmConsumerRequestRules rules;
    struct FdtResources* macNode = (void*)nodes->Mac;
    struct FdtResources  savedMac = *macNode;
    struct FdtProperty   macProperties[32];
    const char           names[] = "hclk\0pclk\0tsu_clk\0tx_clk";
    struct __Rp1Model    model;
    struct Rp1Child*     mac = &model.Mac;
    struct Rp1Runtime    runtime;
    // The driver requests of a MAC prepare that fail, in the order they are
    // sent: clk_sys is asked about once, as its two entries share it, then
    // clk_eth_tsu and clk_eth are asked about and started.
    static const struct {
        uint32_t Clock;
        int      Start;
    } failures[] = {
        { CLOCK_SYS, 0 }, { CLOCK_ETH_TSU, 0 }, { CLOCK_ETH_TSU, 1 }, { CLOCK_ETH, 0 }, { CLOCK_ETH, 1 }
    };

    __BuildRp1(&model, nodes);
    memset(&runtime, 0, sizeof(runtime));
    runtime.Bus = &model.Bus;
    __Enable(&model.Clock, DEVICE_CONTROLLER_CLOCK);
    __Enable(&model.Gpio, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS);

    __FirmwareNodeRp1(mac);
    // A line request before DevicePrepare is refused before anything is sent.
    __LineRequest(mac, DeviceGpioLineOutput, DEVICE_GPIO_LINE_ASSERTED, OS_EBUSY);
    CHECK(g_driver.CallCount == 0);
    __ClockRateRp1(mac, 0);
    CHECK(__Stage(mac, 0, DevicePrepare) == OS_EPERMISSIONS);

    // A driver request that fails at any clock fails the prepare and gives
    // back every clock started before it.
    for (unsigned int i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        if (failures[i].Start) {
            g_driver.StartStatus[failures[i].Clock] = OS_EUNKNOWN;
        } else {
            g_driver.GetEnabledStatus[failures[i].Clock] = OS_EUNKNOWN;
        }
        CHECK(__Stage(mac, 1, DevicePrepare) == OS_EUNKNOWN);
        __CheckReleased(&model);
        g_driver.StartStatus[failures[i].Clock] = OS_EOK;
        g_driver.GetEnabledStatus[failures[i].Clock] = OS_EOK;
    }
    CHECK(g_driver.Starts[CLOCK_ETH_TSU] == g_driver.Stops[CLOCK_ETH_TSU] + 1);
    CHECK(g_driver.Starts[CLOCK_ETH] == g_driver.Stops[CLOCK_ETH] + 1);
    memset(g_driver.GetEnabled, 0, sizeof(g_driver.GetEnabled));
    memset(g_driver.Starts, 0, sizeof(g_driver.Starts));
    memset(g_driver.Stops, 0, sizeof(g_driver.Stops));

    // clk_sys runs already and is never started. clk_eth_tsu and clk_eth are
    // started once each. Nothing is sent for the reset line yet.
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&mac->Consumer, 1) && g_driver.CallCount == 0);
    CHECK(g_driver.GetEnabled[CLOCK_SYS] == 1 && g_driver.Starts[CLOCK_SYS] == 0);
    CHECK(g_driver.Starts[CLOCK_ETH_TSU] == 1 && g_driver.Running[CLOCK_ETH_TSU]);
    CHECK(g_driver.Starts[CLOCK_ETH] == 1 && g_driver.Running[CLOCK_ETH]);

    // The prepared MAC is a user of the GPIO block through the line entry
    // of its plan. Its driver sets the reset line itself with the GPIO line
    // request, and no other user is counted for it. A second pulse sends the
    // same requests. Only the process that prepared the MAC may set the line.
    CHECK(__GpioUsers(&model.Gpio) == 1 && Rp1ChildControllerInUse(&model.Gpio));
    __CheckPulse(mac, 0);
    __CheckPulse(mac, 2);
    CHECK(__GpioUsers(&model.Gpio) == 1);
    CHECK(Rp1ChildResourceControl(mac, 2, OSIOCTLREQUEST_GPIO_LINE, &(struct DeviceGpioLineRequest) {
        .Version = DEVICE_GPIO_LINE_VERSION, .Operation = DeviceGpioLineSetLevel, .Property = "phy-reset-gpios"
    }, sizeof(struct DeviceGpioLineRequest)) == OS_EPERMISSIONS);
    CHECK(g_driver.CallCount == 4);
    __ClockRateRp1(mac, 1);
    CHECK(Rp1ChildRequirePrepared(mac, 2) == OS_EPERMISSIONS);
    CHECK(Rp1ChildRequirePrepared(mac, 1) == OS_EOK);

    // While the MAC is a user of the GPIO block's lines, the driver cannot
    // disable the GPIO kind.
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_GPIO) == OS_EBUSY);
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_DISABLE,
        DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS) == OS_EBUSY);
    CHECK(model.Gpio.Consumer.Controller->Kinds == (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS));

    // A stop is refused while DMA or an interrupt source is in use, and the
    // MAC stays a user of the GPIO block's lines.
    g_dmaLeaseDevice = mac->DeviceId;
    CHECK(__Stage(mac, 1, DeviceStop) == OS_EBUSY);
    CHECK(DmConsumerIsPrepared(&mac->Consumer) && __GpioUsers(&model.Gpio) == 1);
    g_dmaLeaseDevice = UUID_INVALID;
    model.Bus.Runtime = &runtime;
    runtime.Sources[6].Owner = mac;
    CHECK(__Stage(mac, 1, DeviceStop) == OS_EBUSY);
    CHECK(DmConsumerIsPrepared(&mac->Consumer) && __GpioUsers(&model.Gpio) == 1);
    runtime.Sources[6].Owner = NULL;
    model.Bus.State = Rp1BusRemoving;
    CHECK(Rp1ChildRequirePrepared(mac, 1) == OS_EBUSY);
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EBUSY);
    __DriverClearLog();
    __LineRequest(mac, DeviceGpioLineSetLevel, DEVICE_GPIO_LINE_RELEASED, OS_EBUSY);
    CHECK(g_driver.CallCount == 0);
    __CheckShutdownRequests(mac);
    model.Bus.State = Rp1BusRunning;
    model.Bus.Runtime = NULL;

    // Stop gives back the clocks and ends the MAC's use of the line. The
    // line stays an output at the released level, and nothing is sent.
    g_driver.CallCount = 0;
    CHECK(__Stage(mac, 1, DeviceStop) == OS_EOK);
    __CheckReleased(&model);
    CHECK(g_driver.Stops[CLOCK_ETH_TSU] == 1 && g_driver.Stops[CLOCK_ETH] == 1 && g_driver.Stops[CLOCK_SYS] == 0);
    CHECK(g_driver.CallCount == 0 && g_driver.Output[RESET_LINE] && g_driver.Level[RESET_LINE] == 1);
    CHECK(!Rp1ChildControllerInUse(&model.Gpio));

    // A line request that the GPIO block's driver fails answers its error.
    // The MAC stays prepared, and its driver decides what to do.
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EOK);
    for (unsigned int failure = 1; failure <= 2; failure++) {
        __DriverClearLog();
        g_driver.FailGpio = failure;
        g_driver.FailStatus = OS_ETIMEOUT;
        __LineRequest(mac, DeviceGpioLineOutput, DEVICE_GPIO_LINE_ASSERTED, failure == 1 ? OS_ETIMEOUT : OS_EOK);
        __LineRequest(mac, DeviceGpioLineSetLevel, DEVICE_GPIO_LINE_RELEASED, failure == 2 ? OS_ETIMEOUT : OS_EOK);
        CHECK(g_driver.GpioRequests == 2 && DmConsumerIsPreparedBy(&mac->Consumer, 1));
        CHECK(Rp1ChildRequirePrepared(mac, 1) == OS_EOK && __GpioUsers(&model.Gpio) == 1);
    }

    // OS_ENOTSUPPORTED from the driver is a failed request, so the line
    // request reports OS_EDEVFAULT.
    __DriverClearLog();
    g_driver.FailGpio = 1;
    g_driver.FailStatus = OS_ENOTSUPPORTED;
    __LineRequest(mac, DeviceGpioLineOutput, DEVICE_GPIO_LINE_ASSERTED, OS_EDEVFAULT);
    __DriverClearLog();
    CHECK(__Stage(mac, 1, DeviceStop) == OS_EOK);
    __CheckReleased(&model);

    // Without a working GPIO controller the reset line has no owner, so the
    // MAC waits and its prepare is refused before anything is sent.
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    __DriverClearLog();
    CHECK(__MacWaits(mac));
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_ENOTSUPPORTED);
    CHECK(g_driver.CallCount == 0);
    __CheckReleased(&model);
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(!__MacWaits(mac));

    // The driver refuses clk_eth. OS_ENOTSUPPORTED from a driver is a failed
    // request, so the prepare reports OS_EDEVFAULT, and clk_eth_tsu is given
    // back.
    g_driver.GetEnabledStatus[CLOCK_ETH] = OS_ENOTSUPPORTED;
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EDEVFAULT);
    __CheckReleased(&model);
    g_driver.GetEnabledStatus[CLOCK_ETH] = OS_EOK;

    // Clock names in another order. The names are the driver's to read, so
    // deviced prepares the MAC with the clocks of its plan.
    memcpy(macProperties, macNode->View.Properties, macNode->View.PropertyCount * sizeof(*macProperties));
    __SetProperty(macNode, macProperties, "clock-names", names, sizeof(names));
    macNode->ClockNames = (const uint8_t*)names;
    macNode->ClockNamesLength = sizeof(names);
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EOK);
    CHECK(__Stage(mac, 1, DeviceStop) == OS_EOK);
    __CheckReleased(&model);
    *macNode = savedMac;

    // The process of the MAC's driver ends. DmConsumerPreparationEnd
    // gives its clocks and its GPIO lines back, and the MAC stays registered
    // for a later driver. DmConsumerDriverLost calls it with the MAC busy,
    // which testing/firmware/rp1_serial_test.c checks.
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EOK);
    __DriverClearLog();
    __CheckPulse(mac, 0);
    CHECK(__GpioUsers(&model.Gpio) == 1);
    CHECK(!g_dependencyLockHeld);
    Rp1RequestRules(mac, &rules);
    DmConsumerPreparationEnd(&mac->Consumer, &rules.Stage);
    CHECK(!g_dependencyLockHeld);
    __CheckReleased(&model);

    // The MAC leaves the registry without its driver stopping it. Its
    // clocks and its GPIO lines are given back.
    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EOK);
    CHECK(__GpioUsers(&model.Gpio) == 1);
    CHECK(Rp1ChildResourcesDestroy(mac) == OS_EOK);
    __CheckReleased(&model);
    __EndRp1(&model);
}

// Asks the waiting check of the dependency layer about the MAC, as the RP1
// bus does.
static int
__MacWaits(
    _In_ struct Rp1Child* mac)
{
    int waits;

    DmDependencyLock();
    waits = DmConsumerWaitingCheck(&mac->Consumer, DmWaitingLogNone);
    DmDependencyUnlock();
    return waits;
}

// The Compute Module 5 MAC waits for its pin state (eth0_irq_pins on the
// GPIO block), its clocks and the GPIO controller of its PHY reset line, and
// is released only when all three are there. The GPIO block enables its
// GPIO kind and its pin kind with separate requests here, so each of the
// three comes on its own.
static void
__WaitingRp1Cm5(
    _In_ struct __EthernetNodes* nodes)
{
    struct __Rp1Model model;
    struct Rp1Child*  mac = &model.Mac;

    __BuildRp1(&model, nodes);
    mac->Consumer.Binding = DmConsumerBindingWaiting;
    g_jobCount = 0;
    CHECK(__MacWaits(mac));

    // The controller of the reset line comes first, then the clocks. The
    // pin state still has no owner.
    __Enable(&model.Gpio, DEVICE_CONTROLLER_GPIO);
    CHECK(__MacWaits(mac) && mac->Consumer.Binding == DmConsumerBindingWaiting);
    __Enable(&model.Clock, DEVICE_CONTROLLER_CLOCK);
    CHECK(__MacWaits(mac) && mac->Consumer.Binding == DmConsumerBindingWaiting && g_jobCount == 0);

    // The pin owner comes last and the enable releases the MAC.
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(!__MacWaits(mac) && mac->Consumer.Binding == DmConsumerBindingAllowed && g_jobCount == 1);

    // Without the controller of its reset line the MAC waits again.
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(__MacWaits(mac));
    mac->Consumer.Binding = DmConsumerBindingWaiting;
    CHECK(__Controller(&model.Clock, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Controller(&model.Clock, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(mac->Consumer.Binding == DmConsumerBindingWaiting && g_jobCount == 1);
    CHECK(__Controller(&model.Gpio, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(!__MacWaits(mac) && mac->Consumer.Binding == DmConsumerBindingAllowed && g_jobCount == 2);

    // Without the clocks it waits as well.
    CHECK(__Controller(&model.Clock, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__MacWaits(mac));
    CHECK(__Controller(&model.Clock, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(!__MacWaits(mac));
    __EndRp1(&model);
}

// The Compute Module 5 MAC: four clocks and eth0_irq_pins, which makes
// GPIO 37 a GPIO input with a pull-up. Prepare sends the pin state to the
// rp1 driver and has it start the clocks. The reset line requests go to the
// same driver, and stop gives the pin back.
static void
__PrepareRp1Cm5(
    _In_ struct __EthernetNodes* nodes)
{
    struct __Rp1Model model;
    struct Rp1Child*  mac = &model.Mac;

    __BuildRp1(&model, nodes);
    CHECK(mac->Consumer.PlanCount == 6);
    __Enable(&model.Clock, DEVICE_CONTROLLER_CLOCK);
    __Enable(&model.Gpio, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS);

    CHECK(__Stage(mac, 1, DevicePrepare) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&mac->Consumer, 1));
    CHECK(g_driver.Running[CLOCK_ETH] && g_driver.Running[CLOCK_ETH_TSU]);
    CHECK(g_driver.CallCount == 1 && __Logged(0, CallApply, 37U, FdtPinBiasPullUp) && g_driver.Applied[37]);

    // The pin state and the reset line share the GPIO block, and its pin
    // owner and its GPIO lines count their users apart.
    __CheckPulse(mac, 1);
    CHECK(__GpioUsers(&model.Gpio) == 1 && DmDependencyUsers(nodes->Gpio->NodeOffset, FdtPlatformPins) == 1);

    CHECK(__Stage(mac, 1, DeviceStop) == OS_EOK);
    CHECK(g_driver.CallCount == 4 && __Logged(3, CallRestore, 37U, 0) && !g_driver.Applied[37]);
    __CheckReleased(&model);
    CHECK(DmDependencyUsers(nodes->Gpio->NodeOffset, FdtPlatformPins) == 0);
    __EndRp1(&model);
}

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    FILE* file;
    long length;
    void* blob;
    struct __EthernetNodes nodes = { 0 };
    CHECK(argc == 3);
    file = fopen(argv[1], "rb");
    CHECK(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    CHECK(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    CHECK(FdtTreeCreate(blob, (size_t)length, &nodes.Tree) == OS_EOK);
    CHECK(FdtWalkResources(nodes.Tree, __Find, &nodes) == OS_EOK && nodes.Mac != NULL);
    __Plan(&nodes, atoi(argv[2]));
    if (atoi(argv[2]) == TEST_MODE_PI5) {
        __PrepareRp1(&nodes);
    } else if (atoi(argv[2]) == TEST_MODE_CM5) {
        __WaitingRp1Cm5(&nodes);
        __PrepareRp1Cm5(&nodes);
    }
    FdtTreeRelease(nodes.Tree);
    free(blob);
    printf("Ethernet plan and preparation: %s passed\n", argv[1]);
    return 0;
}
