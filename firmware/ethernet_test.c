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
#include "../../services/deviced/bus/rp1/waiting.c"
#include "../../librt/libddk/devices/ethernet.c"
#include "../../librt/libddk/devices/clock.c"
#include "../../librt/libddk/devices/firmware-node.c"
// The GEM driver decodes its AXI settings from the node deviced hands out.
// Decoding the real Pi 5 node checks both sides together.
#include "../../modules/eth/rp1-gem/axi.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t g_registers[3][0x10038 / 4];
static uint32_t g_original[3][0x10038 / 4];
static unsigned int g_ios;

// The lock calls of the dependency layer. The test runs on one thread. Only
// the dependency lock is followed, for the fake rp1 driver below.
static int g_dependencyLockHeld;
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { if (mutex == &g_dependencyLock) { g_dependencyLockHeld = 1; } }
void usched_mtx_unlock(struct usched_mtx* mutex) { if (mutex == &g_dependencyLock) { g_dependencyLockHeld = 0; } }
static unsigned int g_writes;
static unsigned int g_failWrite;
static unsigned int g_failRelease;
// Which of the three register ranges (DeviceIo_t ID 1 to 3) are registered.
static int g_live[4];
static uint64_t g_delayUs;
static struct Rp1Child* g_clientChild;
static int g_badVersion;
oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              device,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    oserr_t status;
    CHECK(device == 42 && g_clientChild != NULL);
    status = Rp1ChildResourceControl(g_clientChild, 1, request, buffer, length);
    if (status == OS_EOK && request == OSIOCTLREQUEST_ETHERNET_CONFIG && g_badVersion) {
        ((struct DeviceEthernetConfiguration*)buffer)->Version = 99;
    }
    return status;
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
oserr_t
DeviceIoCreateMemory(
    _Out_ DeviceIo_t* io,
    _In_  uintptr_t   base,
    _In_  size_t      length)
{
    CHECK(base >= 1 && base <= 3);

    // The kernel refuses a register range that is registered already
    // (__DetectIoOverlaps), so a second mapping of one GPIO range fails.
    if (g_live[base]) {
        return OS_EBUSY;
    }
    g_live[base] = 1;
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
    CHECK(io->Id >= 1 && io->Id <= 3 && g_live[io->Id]);
    g_live[io->Id] = 0;
    g_ios--;
    return OS_EOK;
}
size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      width)
{
    CHECK(width == 4 && offset < io->Access.Memory.Length);
    return g_registers[io->Id - 1][offset / 4];
}
oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      width)
{
    CHECK(width == 4 && offset < io->Access.Memory.Length);
    g_registers[io->Id - 1][offset / 4] = (uint32_t)value;
    return ++g_writes == g_failWrite ? OS_EUNKNOWN : OS_EOK;
}
static int
__TestSleep(
    _In_  const struct timespec* interval,
    _Out_ struct timespec*       remaining)
{
    (void)remaining;
    g_delayUs += (uint64_t)interval->tv_sec * 1000000 + interval->tv_nsec / 1000;
    return 0;
}

// The clocks of the MAC: pclk and hclk are clk_sys, then clk_eth_tsu and
// clk_eth.
#define CLOCK_SYS       12U
#define CLOCK_ETH       16U
#define CLOCK_ETH_TSU   29U
#define CLOCK_SYS_RATE  200000000U
#define CLOCK_ETH_RATE  125000000U
#define CLOCK_TSU_RATE  50000000U

// The device ID of the clock block, the process of its driver and that
// driver's endpoint.
#define CLOCK_DEVICE       18
#define FAKE_DRIVER        1
#define FAKE_DRIVER_HANDLE 77

// The fake rp1 driver behind the controller of the clock block. It stands in
// for the request layer (dependency/controller/calls.c), which refuses an
// ended controller without sending anything. Running is the state of each
// clock as the driver reports it, and clk_sys runs from the start.
// GetEnabledStatus and StartStatus are the driver's answers for one clock,
// OS_EOK unless a case fails them. The register order of the real driver is
// tested in testing/rp1_clocks_test.c.
static struct {
    int          Running[32];
    uint64_t     Rates[32];
    oserr_t      GetEnabledStatus[32];
    oserr_t      StartStatus[32];
    unsigned int GetEnabled[32];
    unsigned int Starts[32];
    unsigned int Stops[32];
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

static oserr_t
__DriverSend(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock)
{
    CHECK(g_dependencyLockHeld && clock < 32);
    if (controller->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    CHECK(controller->Target.DriverHandle == FAKE_DRIVER_HANDLE && controller->Target.DeviceId == CLOCK_DEVICE);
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

// Only the clock kind is accepted on the RP1 bus.
struct DmController* DmGpioFindController(uint32_t gpioNode) { (void)gpioNode; return NULL; }
struct DmController* DmFirmwareFindController(void) { return NULL; }

// The registry knows the fake rp1 driver as the driver of the clock block,
// and its manifest has no controller keys.
oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    if (deviceId != CLOCK_DEVICE || principal != FAKE_DRIVER) {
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

// The children here are never published, so none waits for an owner and no
// release queues a job. rp1_serial_test.c covers the waiting children.
uuid_t usched_job_queue(usched_task_fn entry, void* argument) { (void)entry; (void)argument; CHECK(0); return UUID_INVALID; }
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
__Decode(
    _In_ struct __EthernetNodes* nodes,
    _In_ int                     mode)
{
    int rp1 = mode != TEST_MODE_PI4;
    struct DeviceEthernetConfiguration config;
    struct DeviceEthernetConfiguration before;
    struct FdtPlatformDependencies dependencies;
    struct FdtResources* phy;
    struct FdtResources saved;
    struct FdtProperty properties[32];
    uint8_t badReg[4] = { 0, 0, 0, 32 };
    size_t i;

    CHECK(FdtEthernetConfiguration(nodes->Tree, nodes->Mac->NodeOffset, &config) == OS_EOK);
    // The Compute Module 5 PHY is at MDIO address 0 (ethernet-phy@0), the
    // others at 1.
    CHECK(config.Version == 1 && config.PhyAddress == (mode == TEST_MODE_CM5 ? 0U : 1U) && config.MacPresent == 0);
    CHECK(config.Mode == (rp1 ? DeviceEthernetRgmiiId : DeviceEthernetRgmiiRxId));
    CHECK(config.MdioOffset == (rp1 ? 0 : 0xe14));
    CHECK(config.MdioLength == (rp1 ? 0 : 8));
    CHECK(config.Reset.GpioPresent == (uint32_t)rp1);
    if (rp1) {
        CHECK(config.MdioNode == nodes->Mac->NodeOffset);
        CHECK(config.Reset.Controller == nodes->Gpio->NodeOffset);
        CHECK(config.Reset.Pin == 32 && config.Reset.Flags == 1 && config.Reset.AssertUs == 5000);
    }
    CHECK(FdtPlatformLocalDependencies(nodes->Tree, nodes->Mac->NodeOffset, &dependencies) == OS_EOK);
    CHECK(dependencies.Count == (mode == TEST_MODE_CM5 ? 5U : (rp1 ? 4U : 0U)));
    phy = (void*)FdtTreeNode(nodes->Tree, config.PhyNode);
    saved = *phy;
    before = config;
    phy->Disabled = 1;
    CHECK(FdtEthernetConfiguration(nodes->Tree, nodes->Mac->NodeOffset, &config) == OS_ENOENT);
    CHECK(!memcmp(&config, &before, sizeof(config)));
    *phy = saved;
    memcpy(properties, phy->View.Properties, phy->View.PropertyCount * sizeof(*properties));
    for (i = 0; i < phy->View.PropertyCount; i++) {
        if (!strcmp(properties[i].Name, "reg")) {
            properties[i].Value = badReg;
        }
    }
    phy->Reg = badReg;
    phy->View.Properties = properties;
    CHECK(FdtEthernetConfiguration(nodes->Tree, nodes->Mac->NodeOffset, &config) == OS_EINVALPARAMS);
    CHECK(!memcmp(&config, &before, sizeof(config)));
    *phy = saved;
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

static void
__ConfigurationVariants(
    _In_ struct __EthernetNodes* nodes)
{
    static const char* const modes[] = { "rgmii", "rgmii-id", "rgmii-rxid", "rgmii-txid" };
    struct DeviceEthernetConfiguration config;
    struct DeviceEthernetConfiguration before;
    struct FdtPlatformDependencies     dependencies;
    struct FdtResources*               mac = (void*)nodes->Mac;
    struct FdtResources                savedMac = *mac;
    struct FdtResources*               phy;
    struct FdtResources                savedPhy;
    struct FdtProperty                 macProperties[32];
    struct FdtProperty                 phyProperties[32];
    const uint8_t macAddress[] = { 2, 1, 2, 3, 4, 5 };
    const uint8_t badAddress[] = { 1, 0, 0, 0, 0, 0 };
    const uint8_t zeroAddress[6] = { 0 };
    const uint8_t speed1000[] = { 0, 0, 3, 232 };
    const uint8_t speed100[] = { 0, 0, 0, 100 };
    const uint8_t invalidReference[] = { 255, 255, 255, 254 };
    const uint8_t delay[] = { 0, 0, 0, 7 };
    const uint8_t malformedMode[] = { 'r', 'g', 'm', 'i', 'i' };
    uint8_t resetLine[12];
    uint32_t length;
    unsigned int i;

    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EOK);
    phy = (void*)FdtTreeNode(nodes->Tree, config.PhyNode);
    savedPhy = *phy;
    memcpy(macProperties, mac->View.Properties, mac->View.PropertyCount * sizeof(*macProperties));
    memcpy(phyProperties, phy->View.Properties, phy->View.PropertyCount * sizeof(*phyProperties));
    for (i = 0; i < 4; i++) {
        __SetProperty(mac, macProperties, "phy-mode", modes[i], (uint32_t)strlen(modes[i]) + 1);
        CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EOK);
        CHECK(config.Mode == DeviceEthernetRgmii + i);
    }
    before = config;
    __SetProperty(mac, macProperties, "phy-mode", malformedMode, sizeof(malformedMode));
    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EINVALPARAMS);
    CHECK(!memcmp(&config, &before, sizeof(config)));
    __SetProperty(mac, macProperties, "phy-mode", "sgmii", 6);
    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_ENOTSUPPORTED);
    __SetProperty(mac, macProperties, "phy-mode", "rgmii-rxid", 11);
    __SetProperty(mac, macProperties, "local-mac-address", macAddress, sizeof(macAddress));
    __SetProperty(mac, macProperties, "mac-address", badAddress, sizeof(badAddress));
    __SetProperty(mac, macProperties, "max-speed", speed1000, sizeof(speed1000));
    __SetProperty(phy, phyProperties, "max-speed", speed100, sizeof(speed100));
    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EOK);
    CHECK(config.MaxSpeed == 100 && config.MacPresent && !memcmp(config.Mac, macAddress, 6));
    __SetProperty(mac, macProperties, "mac-address", macAddress, sizeof(macAddress));
    __SetProperty(mac, macProperties, "local-mac-address", zeroAddress, sizeof(zeroAddress));
    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EOK);
    CHECK(config.MacPresent && !memcmp(config.Mac, macAddress, 6));
    before = config;
    __SetProperty(mac, macProperties, "mac-address", macAddress, 5);
    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EINVALPARAMS);
    CHECK(!memcmp(&config, &before, sizeof(config)));
    __SetProperty(mac, macProperties, "mac-address", macAddress, sizeof(macAddress));
    __SetProperty(mac, macProperties, "phy-handle", invalidReference, 4);
    CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) != OS_EOK);
    *mac = savedMac;
    *phy = savedPhy;

    // Generic requirements on a PHY cannot disappear from platform preparation.
    memcpy(phyProperties, phy->View.Properties, phy->View.PropertyCount * sizeof(*phyProperties));
    __SetProperty(phy, phyProperties, "power-domains", invalidReference, 4);
    CHECK(FdtPlatformLocalDependencies(nodes->Tree, mac->NodeOffset, &dependencies) != OS_EOK);
    *phy = savedPhy;
    if (nodes->Gpio != NULL) {
        memcpy(macProperties, mac->View.Properties, mac->View.PropertyCount * sizeof(*macProperties));
        memcpy(phyProperties, phy->View.Properties, phy->View.PropertyCount * sizeof(*phyProperties));
        memcpy(resetLine, FdtProperty(&mac->View, "phy-reset-gpios", &length), 12);
        for (i = 0; i < mac->View.PropertyCount; i++) {
            if (!strcmp(macProperties[i].Name, "phy-reset-gpios")) {
                macProperties[i].Name = "test-removed-gpio";
            }
        }
        mac->View.Properties = macProperties;
        __SetProperty(phy, phyProperties, "reset-gpios", resetLine, 12);
        __SetProperty(phy, phyProperties, "reset-assert-us", delay, 4);
        __SetProperty(phy, phyProperties, "reset-deassert-us", delay, 4);
        CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_EOK);
        CHECK(config.Reset.AssertUs == 7 && config.Reset.DeassertUs == 7);
        __SetProperty(mac, macProperties, "phy-reset-gpios", resetLine, 12);
        CHECK(FdtEthernetConfiguration(nodes->Tree, mac->NodeOffset, &config) == OS_ENOTSUPPORTED);
        *mac = savedMac;
        *phy = savedPhy;
    }
}

// A GEM child answers firmware node requests before DevicePrepare, and the
// driver finds its AXI settings in the answer. The Pi 5 tree sets both
// pipelines to 8 and asks for the AW2B fill.
static void
__FirmwareNodeRp1(
    _In_ struct Rp1Child* mac)
{
    struct DeviceFirmwareNodeRequest request = { .Reserved = 1 };
    DeviceFirmwareNode_t node;
    Rp1GemAxi_t axi;

    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_FIRMWARE_NODE, &request, sizeof(request)) == OS_EINVALPARAMS);
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_FIRMWARE_NODE, &request, 4) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareNodeRead(42, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeProperty(&node, "phy-mode", NULL) != NULL);
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EOK);
    CHECK(axi.Fields == (RP1_GEM_AXI_READ_PIPE | RP1_GEM_AXI_WRITE_PIPE | RP1_GEM_AXI_WRITE_FILL));
    CHECK(axi.ReadPipe == 8 && axi.WritePipe == 8);
    DeviceFirmwareNodeDestroy(&node);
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

// The rp1 driver prepares the clock block and enables it as a clock
// controller, as modules/platform/rp1 does.
static void
__EnableClocks(
    _InOut_ struct Rp1Child* clock)
{
    struct DeviceControllerRequest controller = { .Kinds = DEVICE_CONTROLLER_CLOCK };
    enum DeviceStage               stage = DevicePrepare;

    clock->DeviceId = CLOCK_DEVICE;
    CHECK(Rp1ChildResourceControl(clock, FAKE_DRIVER, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) ==
        OS_EOK);
    CHECK(Rp1ChildResourceControl(clock, FAKE_DRIVER, OSIOCTLREQUEST_CONTROLLER_ENABLE, &controller,
        sizeof(controller)) == OS_EOK);
    CHECK(clock->Consumer.Controller != NULL);
}

// The rp1 driver gives its controller back and stops the clock block.
static void
__DisableClocks(
    _InOut_ struct Rp1Child* clock)
{
    struct DeviceControllerRequest controller = { .Kinds = DEVICE_CONTROLLER_CLOCK };
    enum DeviceStage               stage = DeviceStop;

    CHECK(Rp1ChildResourceControl(clock, FAKE_DRIVER, OSIOCTLREQUEST_CONTROLLER_DISABLE, &controller,
        sizeof(controller)) == OS_EOK);
    CHECK(Rp1ChildResourceControl(clock, FAKE_DRIVER, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) ==
        OS_EOK);
    CHECK(clock->Consumer.Controller == NULL);
}

// The MAC holds no clock: clk_eth and clk_eth_tsu are stopped again, and the
// clock owner has no user.
static void
__CheckClocksReleased(
    _In_ const struct Rp1Child* mac,
    _In_ const struct Rp1Child* clock)
{
    CHECK(mac->Consumer.Preparation == NULL && !DmConsumerIsPrepared(&mac->Consumer));
    CHECK(!g_driver.Running[CLOCK_ETH] && !g_driver.Running[CLOCK_ETH_TSU] && g_driver.Running[CLOCK_SYS]);
    CHECK(DmDependencyUsers(clock->Firmware.NodeOffset) == 0);
}

static void
__PrepareRp1(
    _In_ struct __EthernetNodes* nodes)
{
    struct FdtPciHost host = { .Tree = nodes->Tree };
    PciNativeHeader_t header = { .Revision = 0 };
    struct PciDevice parent = { .Header = &header };
    struct Rp1Bus bus = { .Host = &host, .Parent = &parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0 };
    struct Rp1Child mac = { .Bus = &bus };
    struct Rp1Child clock = { .Bus = &bus };
    struct Rp1Child gpio = { .Bus = &bus };
    enum DeviceStage stage;
    struct DeviceEthernetConfiguration config;
    struct Rp1Runtime runtime = { .Bus = &bus };
    uint32_t reserved = 0;
    // The driver requests of a MAC prepare that fail, in the order they are
    // sent: clk_sys is asked about once, as its two entries share it, then
    // clk_eth_tsu and clk_eth are asked about and started.
    static const struct {
        uint32_t Clock;
        int      Start;
    } failures[] = {
        { CLOCK_SYS, 0 }, { CLOCK_ETH_TSU, 0 }, { CLOCK_ETH_TSU, 1 }, { CLOCK_ETH, 0 }, { CLOCK_ETH, 1 }
    };

    bus.Children = &mac;
    mac.Next = &clock;
    clock.Next = &gpio;
    mac.Firmware.NodeOffset = nodes->Mac->NodeOffset;
    mac.Firmware.Compatible = (const char*)nodes->Mac->Compatible;
    mac.Firmware.CompatibleLength = nodes->Mac->CompatibleLength;
    clock.Firmware.NodeOffset = nodes->Clock->NodeOffset;
    clock.Firmware.Compatible = (const char*)nodes->Clock->Compatible;
    clock.Firmware.CompatibleLength = nodes->Clock->CompatibleLength;
    gpio.Firmware.NodeOffset = nodes->Gpio->NodeOffset;
    gpio.Firmware.Compatible = (const char*)nodes->Gpio->Compatible;
    gpio.Firmware.CompatibleLength = nodes->Gpio->CompatibleLength;
    clock.Firmware.RegisterCount = 1;
    clock.Firmware.Registers[0] = (struct FdtRp1Range) { .Base = 1, .Length = sizeof(g_registers[0]) };
    gpio.Firmware.RegisterCount = 3;
    gpio.Firmware.Registers[0] = (struct FdtRp1Range) { .Base = 2, .Length = sizeof(g_registers[1]) };
    gpio.Firmware.Registers[2] = (struct FdtRp1Range) { .Base = 3, .Length = sizeof(g_registers[2]) };
    memcpy(g_original, g_registers, sizeof(g_original));
    __DriverReset();

    // The children get their dependency records and the GPIO block its pin
    // state owner, as Rp1BusCreate does. The rp1 driver then enables the
    // clock block.
    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    CHECK(Rp1PinsRegister(&bus) == OS_EOK && bus.Pins != NULL);
    __EnableClocks(&clock);

    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_ETHERNET_CONFIG, &config, sizeof(config)) == OS_EOK);
    CHECK(config.Mode == DeviceEthernetRgmiiId);
    g_clientChild = &mac;
    CHECK(DeviceEthernetGetConfiguration(42, &config) == OS_EOK);
    CHECK(config.Mode == DeviceEthernetRgmiiId && config.Reset.Pin == 32);
    g_badVersion = 1;
    CHECK(DeviceEthernetGetConfiguration(42, &config) == OS_EPROTOCOL);
    CHECK(config.Version == 1);
    g_badVersion = 0;
    __FirmwareNodeRp1(&mac);
    __ClockRateRp1(&mac, 0);
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 0, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EPERMISSIONS);

    // A driver request that fails at any clock fails the prepare and gives
    // back every clock started before it.
    for (unsigned int i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        if (failures[i].Start) {
            g_driver.StartStatus[failures[i].Clock] = OS_EUNKNOWN;
        } else {
            g_driver.GetEnabledStatus[failures[i].Clock] = OS_EUNKNOWN;
        }
        CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EUNKNOWN);
        CHECK(mac.Ethernet == NULL && g_ios == 0);
        __CheckClocksReleased(&mac, &clock);
        g_driver.StartStatus[failures[i].Clock] = OS_EOK;
        g_driver.GetEnabledStatus[failures[i].Clock] = OS_EOK;
    }
    CHECK(g_driver.Starts[CLOCK_ETH_TSU] == g_driver.Stops[CLOCK_ETH_TSU] + 1);
    CHECK(g_driver.Starts[CLOCK_ETH] == g_driver.Stops[CLOCK_ETH] + 1);
    memset(g_driver.GetEnabled, 0, sizeof(g_driver.GetEnabled));
    memset(g_driver.Starts, 0, sizeof(g_driver.Starts));
    memset(g_driver.Stops, 0, sizeof(g_driver.Stops));

    // clk_sys runs already and is never started. clk_eth_tsu and clk_eth are
    // started once each. Nothing is mapped for the clocks.
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&mac.Consumer, 1) && g_ios == 0);
    CHECK(g_driver.GetEnabled[CLOCK_SYS] == 1 && g_driver.Starts[CLOCK_SYS] == 0);
    CHECK(g_driver.Starts[CLOCK_ETH_TSU] == 1 && g_driver.Running[CLOCK_ETH_TSU]);
    CHECK(g_driver.Starts[CLOCK_ETH] == 1 && g_driver.Running[CLOCK_ETH]);
    CHECK(Rp1ChildResourceControl(&mac, 2, OSIOCTLREQUEST_ETHERNET_PHY_RESET, &reserved, 4) == OS_EPERMISSIONS);
    // The first pulse maps the control and pad registers of the reset line.
    CHECK(DeviceEthernetResetPhy(42) == OS_EOK);
    CHECK(g_delayUs == 5000 && (g_registers[1][0x4024 / 4] & 0xf000) == 0xf000 && g_ios == 2);
    __ClockRateRp1(&mac, 1);
    CHECK(Rp1ChildRequirePrepared(&mac, 2) == OS_EPERMISSIONS);
    CHECK(Rp1ChildRequirePrepared(&mac, 1) == OS_EOK);
    stage = DeviceStop;
    mac.Resources.DmaReferences = 1;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    CHECK(DmConsumerIsPrepared(&mac.Consumer) && mac.Ethernet != NULL);
    mac.Resources.DmaReferences = 0;
    bus.Runtime = &runtime;
    runtime.Sources[6].Owner = &mac;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    CHECK(DmConsumerIsPrepared(&mac.Consumer) && mac.Ethernet != NULL);
    runtime.Sources[6].Owner = NULL;
    bus.State = Rp1BusRemoving;
    CHECK(Rp1ChildRequirePrepared(&mac, 1) == OS_EBUSY);
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    // Children other than GEM also refuse prepare and start during removal,
    // and still accept stop.
    CHECK(Rp1ChildResourceControl(&gpio, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    CHECK(!DmConsumerIsPrepared(&gpio.Consumer));
    stage = DeviceStart;
    CHECK(Rp1ChildResourceControl(&gpio, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&gpio, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    bus.State = Rp1BusRunning;
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&gpio, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(DmConsumerIsPrepared(&gpio.Consumer));
    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&gpio, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(!DmConsumerIsPrepared(&gpio.Consumer));
    bus.Runtime = NULL;
    // Stop restores the reset line through the pin owner's mappings of the
    // GPIO block, which stay until the owner is removed with the bus, and
    // stops the two clocks that were started.
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(g_ios == 2 && !mac.Ethernet);
    __CheckClocksReleased(&mac, &clock);
    CHECK(g_driver.Stops[CLOCK_ETH_TSU] == 1 && g_driver.Stops[CLOCK_ETH] == 1 && g_driver.Stops[CLOCK_SYS] == 0);
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));

    for (unsigned int failure = 1; failure <= 3; failure++) {
        stage = DevicePrepare;
        CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
        g_writes = 0;
        g_failWrite = failure;
        CHECK(DeviceEthernetResetPhy(42) == OS_EUNKNOWN);
        // A failed pulse blocks DMA and interrupts until the next prepare.
        CHECK(Rp1EthernetResetFailed(&mac) && mac.Ethernet != NULL);
        CHECK(Rp1ChildRequirePrepared(&mac, 1) == OS_EBUSY);
        stage = DeviceStart;
        CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
        stage = DeviceStop;
        CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
        CHECK(g_ios == 2 && !mac.Ethernet);
        __CheckClocksReleased(&mac, &clock);
        CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));
        g_failWrite = 0;
    }

    // The driver refuses clk_eth. OS_ENOTSUPPORTED from a driver is a failed
    // request, so the prepare reports OS_EDEVFAULT, and clk_eth_tsu is given
    // back.
    g_driver.GetEnabledStatus[CLOCK_ETH] = OS_ENOTSUPPORTED;
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EDEVFAULT);
    CHECK(g_ios == 2 && !mac.Ethernet);
    __CheckClocksReleased(&mac, &clock);
    g_driver.GetEnabledStatus[CLOCK_ETH] = OS_EOK;

    // A prepare after a failed pulse undoes the old one first, the reset
    // line included, and the MAC can be used again.
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    g_writes = 0;
    g_failWrite = 2;
    CHECK(DeviceEthernetResetPhy(42) == OS_EUNKNOWN && Rp1EthernetResetFailed(&mac));
    g_failWrite = 0;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(!Rp1EthernetResetFailed(&mac) && Rp1ChildRequirePrepared(&mac, 1) == OS_EOK);
    CHECK(DeviceEthernetResetPhy(42) == OS_EOK);
    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    __CheckClocksReleased(&mac, &clock);
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));

    // The bus ends: the rp1 driver gives its controller back, and the pin
    // state owner goes with the last mapping.
    __DisableClocks(&clock);
    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(Rp1PinsRemove(&bus) == OS_EOK);
    CHECK(g_ios == 0 && g_owners == NULL && g_controllers == NULL);
}

// The Compute Module 5 MAC: four clocks and eth0_irq_pins, which makes
// GPIO 37 (pin 3 of bank 2) a GPIO input with a pull-up. Prepare applies the
// pin state through the RP1 pin owner and has the rp1 driver start the
// clocks, and stop writes every register back and stops them again.
static void
__PrepareRp1Cm5(
    _In_ struct __EthernetNodes* nodes)
{
    struct FdtPciHost host = { .Tree = nodes->Tree };
    PciNativeHeader_t header = { .Revision = 0 };
    struct PciDevice parent = { .Header = &header };
    struct Rp1Bus bus = { .Host = &host, .Parent = &parent, .State = Rp1BusRunning, .ChipId = RP1_CHIP_ID_C0 };
    struct Rp1Child mac = { .Bus = &bus };
    struct Rp1Child clock = { .Bus = &bus };
    struct Rp1Child gpio = { .Bus = &bus };
    enum DeviceStage stage;
    uint32_t control = RP1_GPIO_CTRL(2U, 3U) / 4;
    uint32_t pad = RP1_PADS_GPIO(2U, 3U) / 4;

    bus.Children = &mac;
    mac.Next = &clock;
    clock.Next = &gpio;
    mac.Firmware.NodeOffset = nodes->Mac->NodeOffset;
    mac.Firmware.Compatible = (const char*)nodes->Mac->Compatible;
    mac.Firmware.CompatibleLength = nodes->Mac->CompatibleLength;
    clock.Firmware.NodeOffset = nodes->Clock->NodeOffset;
    clock.Firmware.Compatible = (const char*)nodes->Clock->Compatible;
    clock.Firmware.CompatibleLength = nodes->Clock->CompatibleLength;
    gpio.Firmware.NodeOffset = nodes->Gpio->NodeOffset;
    gpio.Firmware.Compatible = (const char*)nodes->Gpio->Compatible;
    gpio.Firmware.CompatibleLength = nodes->Gpio->CompatibleLength;
    clock.Firmware.RegisterCount = 1;
    clock.Firmware.Registers[0] = (struct FdtRp1Range) { .Base = 1, .Length = sizeof(g_registers[0]) };
    gpio.Firmware.RegisterCount = 3;
    gpio.Firmware.Registers[0] = (struct FdtRp1Range) { .Base = 2, .Length = sizeof(g_registers[1]) };
    gpio.Firmware.Registers[2] = (struct FdtRp1Range) { .Base = 3, .Length = sizeof(g_registers[2]) };
    memset(g_registers, 0, sizeof(g_registers));

    // GPIO 37 as RP1 leaves it after reset: no function (31), output driver
    // off, pull-down.
    g_registers[1][control] = 0x1fU;
    g_registers[2][pad] = RP1_PADS_OUTPUT_DISABLE | RP1_PADS_PULL_DOWN;
    memcpy(g_original, g_registers, sizeof(g_original));
    g_writes = 0;
    g_failWrite = 0;
    __DriverReset();

    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    CHECK(mac.Consumer.PlanCount == 5);
    CHECK(Rp1PinsRegister(&bus) == OS_EOK && bus.Pins != NULL);
    __EnableClocks(&clock);

    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&mac.Consumer, 1));
    CHECK(g_driver.Running[CLOCK_ETH] && g_driver.Running[CLOCK_ETH_TSU]);
    CHECK((g_registers[1][control] & RP1_GPIO_CTRL_FUNCSEL_MASK) == RP1_GPIO_CTRL_FUNCSEL_GPIO);
    CHECK(g_registers[2][pad] == (RP1_PADS_INPUT_ENABLE | RP1_PADS_PULL_UP));

    // The pin state mapped the GPIO block. The PHY reset on GPIO 32 uses the
    // same mappings, as the kernel refuses a second registration of a range
    // (which failed on a Compute Module 5 with OS_EBUSY).
    g_clientChild = &mac;
    CHECK(DeviceEthernetResetPhy(42) == OS_EOK);
    CHECK((g_registers[1][RP1_GPIO32_CTRL / 4] & 0xf000) == 0xf000 && g_ios == 2);

    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(!DmConsumerIsPrepared(&mac.Consumer) && mac.Ethernet == NULL);
    __CheckClocksReleased(&mac, &clock);
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));

    __DisableClocks(&clock);
    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(Rp1PinsRemove(&bus) == OS_EOK);
    CHECK(g_ios == 0 && g_owners == NULL && g_controllers == NULL);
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
    __Decode(&nodes, atoi(argv[2]));
    __ConfigurationVariants(&nodes);
    if (atoi(argv[2]) == TEST_MODE_PI5) {
        __PrepareRp1(&nodes);
    } else if (atoi(argv[2]) == TEST_MODE_CM5) {
        __PrepareRp1Cm5(&nodes);
    }
    FdtTreeRelease(nodes.Tree);
    free(blob);
    printf("Ethernet firmware and preparation: %s passed\n", argv[1]);
    return 0;
}
