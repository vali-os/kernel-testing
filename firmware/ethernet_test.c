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
#include "../../services/deviced/bus/rp1/steps.c"
#include "../../services/deviced/bus/rp1/clocks.c"
#include "../../services/deviced/bus/rp1/pins.c"
#include "../../services/deviced/bus/rp1/ethernet.c"
#include "../../services/deviced/bus/rp1/serial.c"
// Rp1RuntimeChildHoldsSource is the real one, so the test reaches the source
// owner check through the same code as the service.
#include "../../services/deviced/bus/rp1/runtime-source.c"
#include "../../services/deviced/bus/rp1/child-resources.c"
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

// The lock calls of the dependency layer. The test runs on one thread.
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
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
// request is refused as busy. After it, pclk and hclk report clk_sys.
static void
__ClockRateRp1(
    _In_ struct Rp1Child* mac,
    _In_ int              prepared)
{
    struct DeviceClockRequest request = { 0 };
    uint64_t rate = 0;

    if (!prepared) {
        CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EBUSY);
        CHECK(request.Rate == 0);
        return;
    }

    for (uint32_t index = 0; index < 2; index++) {
        request = (struct DeviceClockRequest) { .Index = index };
        CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_EOK);
        CHECK(request.Rate == RP1_CLK_SYS_RATE_HZ);
    }
    CHECK(DeviceClockGetRate(42, 0, &rate) == OS_EOK && rate == 200000000U);

    request = (struct DeviceClockRequest) { .Index = 2 };
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_ENOTSUPPORTED);
    request = (struct DeviceClockRequest) { .Index = 3 };
    CHECK(Rp1ChildResourceControl(mac, 1, OSIOCTLREQUEST_CLOCK_RATE, &request, sizeof(request)) == OS_ENOTSUPPORTED);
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
    unsigned int failure;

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
    g_registers[0][0x8000 / 4] = 0x80000001;
    g_registers[0][0x8008 / 4] = 20;
    g_registers[0][0x8010 / 4] = 0x51000;
    g_registers[0][0x8014 / 4] = 0x800;
    g_registers[0][0x14 / 4] = 2;
    g_registers[0][0x18 / 4] = 1;
    memcpy(g_original, g_registers, sizeof(g_original));

    // The children get their dependency records, and the clock block and the
    // GPIO block their owners, as Rp1BusCreate does.
    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    CHECK(Rp1ClocksRegister(&bus) == OS_EOK && bus.Clocks != NULL);
    CHECK(Rp1PinsRegister(&bus) == OS_EOK && bus.Pins != NULL);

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
    for (failure = 1; failure <= 4; failure++) {
        g_failWrite = failure;
        g_writes = 0;
        CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EUNKNOWN);
        // The clock owner keeps the clock block mapped until it is removed.
        CHECK(mac.Ethernet == NULL && mac.Consumer.Preparation == NULL && g_ios == 1);
        CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));
    }
    g_failWrite = 0;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&mac.Consumer, 1) && g_ios == 1);
    CHECK(g_registers[0][0x68 / 4] == 1 && (g_registers[0][0x64 / 4] & RP1_CLK_CTRL_ENABLE));
    CHECK(g_registers[0][0x138 / 4] == 1 && (g_registers[0][0x134 / 4] & RP1_CLK_CTRL_ENABLE));
    CHECK(Rp1ChildResourceControl(&mac, 2, OSIOCTLREQUEST_ETHERNET_PHY_RESET, &reserved, 4) == OS_EPERMISSIONS);
    // The first pulse maps the control and pad registers of the reset line.
    CHECK(DeviceEthernetResetPhy(42) == OS_EOK);
    CHECK(g_delayUs == 5000 && (g_registers[1][0x4024 / 4] & 0xf000) == 0xf000 && g_ios == 3);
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
    CHECK(Rp1ChildResourceControl(&clock, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    CHECK(!DmConsumerIsPrepared(&clock.Consumer));
    stage = DeviceStart;
    CHECK(Rp1ChildResourceControl(&clock, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EBUSY);
    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&clock, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    bus.State = Rp1BusRunning;
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&clock, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(DmConsumerIsPrepared(&clock.Consumer));
    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&clock, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(!DmConsumerIsPrepared(&clock.Consumer));
    bus.Runtime = NULL;
    // Stop restores the reset line through the pin owner's mappings of the
    // GPIO block, which stay until the owner is removed with the bus.
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(g_ios == 3 && !mac.Ethernet && mac.Consumer.Preparation == NULL);
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));

    for (failure = 1; failure <= 3; failure++) {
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
        CHECK(g_ios == 3 && !mac.Ethernet && mac.Consumer.Preparation == NULL);
        CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));
        g_failWrite = 0;
    }
    g_registers[0][0x8010 / 4] = 0x21000;
    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_ENOTSUPPORTED);
    CHECK(g_ios == 3 && !mac.Ethernet && mac.Consumer.Preparation == NULL);
    memcpy(g_registers, g_original, sizeof(g_original));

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
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));

    // The bus ends: the owners go, and with them the last mapping.
    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(Rp1PinsRemove(&bus) == OS_EOK && Rp1ClocksRemove(&bus) == OS_EOK);
    CHECK(g_ios == 0 && g_owners == NULL);
}

// The Compute Module 5 MAC: four clocks and eth0_irq_pins, which makes
// GPIO 37 (pin 3 of bank 2) a GPIO input with a pull-up. Prepare applies the
// pin state through the RP1 pin owner, and stop writes every register back.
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
    g_registers[0][0x8000 / 4] = 0x80000001;
    g_registers[0][0x8008 / 4] = 20;
    g_registers[0][0x8010 / 4] = 0x51000;
    g_registers[0][0x8014 / 4] = 0x800;
    g_registers[0][0x14 / 4] = 2;
    g_registers[0][0x18 / 4] = 1;

    // GPIO 37 as RP1 leaves it after reset: no function (31), output driver
    // off, pull-down.
    g_registers[1][control] = 0x1fU;
    g_registers[2][pad] = RP1_PADS_OUTPUT_DISABLE | RP1_PADS_PULL_DOWN;
    memcpy(g_original, g_registers, sizeof(g_original));
    g_writes = 0;
    g_failWrite = 0;

    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildDependenciesCollect(child) == OS_EOK);
    }
    CHECK(mac.Consumer.PlanCount == 5);
    CHECK(Rp1ClocksRegister(&bus) == OS_EOK && bus.Clocks != NULL);
    CHECK(Rp1PinsRegister(&bus) == OS_EOK && bus.Pins != NULL);

    stage = DevicePrepare;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(DmConsumerIsPreparedBy(&mac.Consumer, 1));
    CHECK(g_registers[0][0x68 / 4] == 1 && (g_registers[0][0x64 / 4] & RP1_CLK_CTRL_ENABLE));
    CHECK(g_registers[0][0x138 / 4] == 1 && (g_registers[0][0x134 / 4] & RP1_CLK_CTRL_ENABLE));
    CHECK((g_registers[1][control] & RP1_GPIO_CTRL_FUNCSEL_MASK) == RP1_GPIO_CTRL_FUNCSEL_GPIO);
    CHECK(g_registers[2][pad] == (RP1_PADS_INPUT_ENABLE | RP1_PADS_PULL_UP));

    // The pin state mapped the GPIO block. The PHY reset on GPIO 32 uses the
    // same mappings, as the kernel refuses a second registration of a range
    // (which failed on a Compute Module 5 with OS_EBUSY).
    g_clientChild = &mac;
    CHECK(DeviceEthernetResetPhy(42) == OS_EOK);
    CHECK((g_registers[1][RP1_GPIO32_CTRL / 4] & 0xf000) == 0xf000 && g_ios == 3);

    stage = DeviceStop;
    CHECK(Rp1ChildResourceControl(&mac, 1, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    CHECK(!DmConsumerIsPrepared(&mac.Consumer) && mac.Ethernet == NULL);
    CHECK(!memcmp(g_original, g_registers, sizeof(g_original)));

    for (struct Rp1Child* child = bus.Children; child != NULL; child = child->Next) {
        CHECK(Rp1ChildResourcesDestroy(child) == OS_EOK);
    }
    CHECK(Rp1PinsRemove(&bus) == OS_EOK && Rp1ClocksRemove(&bus) == OS_EOK);
    CHECK(g_ios == 0 && g_owners == NULL);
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
