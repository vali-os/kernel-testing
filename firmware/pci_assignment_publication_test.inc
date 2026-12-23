// Verify that publication supplies an assigned MMIO resource to the driver.
static uint32_t g_assignmentConfig[64];

static size_t
__AssignmentRead(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t width)
{
    return g_assignmentConfig[reg / 4];
}

static void
__AssignmentWrite(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    g_assignmentConfig[reg / 4] = value;
}

static void
__PublicationBarAssignment(void)
{
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 50, .BusEnd = 2 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    struct FdtPciHost firmware = {
        .WindowCount = 1,
        .Windows = {{ .Space = FdtPciSpaceMemory32, .BusBase = 0xc0000000,
            .PhysicalBase = 0x600000000ULL, .Length = 0x4000000 }}
    };
    const struct PciHostOperations operations = {
        .Read = __AssignmentRead, .Write = __AssignmentWrite
    };
    const struct PciHostOperations* original;
    struct DmStartupResult result;
    PciHost_t* host;
    PciDevice_t* endpoint;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    endpoint = __PublicationFunction(host->RootDevice, 0);
    endpoint->Resources.Bars[0] = (struct PciBar) {
        .State = PciBarUnassigned, .Space = 2, .Size = 0x1000
    };
    original = host->Operations;
    host->Operations = &operations;
    host->Firmware = &firmware;
    CHECK(PciHostLoadDtWindows(host) == OS_EOK);
    memset(g_assignmentConfig, 0, sizeof(g_assignmentConfig));
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_assignmentConfig[4] == 0xc0000000);
    CHECK(endpoint->Resources.Bars[0].State == PciBarAssigned);
    CHECK(endpoint->PublishedIo[0].Type == DeviceIoMemoryBased);
    CHECK(endpoint->PublishedIo[0].Access.Memory.PhysicalBase == 0x600000000ULL);
    CHECK(endpoint->PublishedIo[0].Access.Memory.Length == 0x1000);
    host->Firmware = NULL;
    host->Operations = original;
    CHECK(PciHostDestroy(host) == OS_EOK);
}

// The configuration space of the functions of __PublicationUnplacedBars, one
// for each slot. The command register is the first half of register 4.
static uint32_t g_unplacedConfig[8][64];

static size_t
__UnplacedRead(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t width)
{
    uint32_t value;

    CHECK(slot < 8 && reg < 256);
    value = g_unplacedConfig[slot][reg / 4] >> ((reg & 3) * 8);
    return width == 4 ? value : value & ((1U << (width * 8)) - 1);
}

static void
__UnplacedWrite(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    unsigned int shift = (reg & 3) * 8;
    uint32_t     mask = width == 4 ? UINT32_MAX : ((1U << (width * 8)) - 1) << shift;

    CHECK(slot < 8 && reg < 256);
    g_unplacedConfig[slot][reg / 4] = (g_unplacedConfig[slot][reg / 4] & ~mask) | (((uint32_t)value << shift) & mask);
}

static unsigned int
__UnplacedCommand(
    _In_ PciDevice_t* device)
{
    return g_unplacedConfig[device->Slot][1] & 0xffff;
}

// The handler of one function answers OS_EBUSY once, so the host needs two
// startup passes. The function of the other handler must never be attached.
static unsigned int g_busyAttaches;

static oserr_t
__BusyAttach(
    _In_ PciDevice_t* device,
    _In_ const struct PciFunctionResources* resources,
    _Out_ void** attachment)
{
    *attachment = NULL;
    return ++g_busyAttaches == 1 ? OS_EBUSY : OS_ENOTSUPPORTED;
}

static oserr_t
__ForbiddenAttach(
    _In_ PciDevice_t* device,
    _In_ const struct PciFunctionResources* resources,
    _Out_ void** attachment)
{
    CHECK(0);
    return OS_EOK;
}

static const struct PciFunctionHandler g_busyHandler = { .Attach = __BusyAttach };
static const struct PciFunctionHandler g_forbiddenHandler = { .Attach = __ForbiddenAttach };

static oserr_t
__UnplacedControl(
    _In_ PciDevice_t* device,
    _In_ unsigned int flags)
{
    struct OSIOCtlBusControl control = { .Flags = flags };

    return __PciBusControl(device, 700, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control));
}

static oserr_t
__UnplacedStage(
    _In_ PciDevice_t* device,
    _In_ enum DeviceStage stage)
{
    return __PciBusControl(device, 700, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
}

// A host with one memory window of 64 MiB and five functions, whose firmware
// left decoding on:
// - ioBar has a memory BAR and an I/O BAR, for which there is no window.
// - memoryBar has a memory BAR larger than the window, a small one and MSI-X.
// - bridge has a memory BAR larger than the window, and behind is behind it.
// - served has a function handler and a memory BAR larger than the window.
// - busy has a handler that needs a second startup pass.
// The host is published with all of them, and nothing turns on the decoding
// that covers a BAR without an address.
static void
__PublicationUnplacedBars(void)
{
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 51, .BusEnd = 2 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    struct FdtPciHost firmware = {
        .WindowCount = 1,
        .Windows = {{ .Space = FdtPciSpaceMemory32, .BusBase = 0xc0000000,
            .PhysicalBase = 0x600000000ULL, .Length = 0x4000000 }}
    };
    const struct PciHostOperations operations = {
        .Read = __UnplacedRead, .Write = __UnplacedWrite
    };
    const struct PciBar             small = { .State = PciBarUnassigned, .Space = 2, .Size = 0x1000 };
    const struct PciBar             large = { .State = PciBarUnassigned, .Space = 2, .Size = 0x8000000 };
    const struct PciBar             port = { .State = PciBarUnassigned, .Space = 1, .Attributes = 1, .Size = 0x20 };
    const struct PciHostOperations* original;
    struct DmStartupResult          result;
    struct DeviceResources          resources;
    struct PciInterruptSupport      support;
    struct PciInterruptRequest      reserve = {
        .Operation = PciInterruptReserve, .Strategy = INTERRUPT_STRATEGY_MSIX, .Allocation = 5, .Count = 1
    };
    PciHost_t*                      host;
    PciDevice_t*                    ioBar;
    PciDevice_t*                    memoryBar;
    PciDevice_t*                    bridge;
    PciDevice_t*                    behind;
    PciDevice_t*                    served;
    PciDevice_t*                    busy;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    ioBar = __PublicationFunction(host->RootDevice, 0);
    memoryBar = __PublicationFunction(host->RootDevice, 0);
    bridge = __PublicationFunction(host->RootDevice, 1);
    behind = __PublicationFunction(bridge, 0);
    served = __PublicationFunction(host->RootDevice, 0);
    busy = __PublicationFunction(host->RootDevice, 0);
    memoryBar->Slot = 1;
    bridge->Slot = 2;
    behind->Slot = 3;
    served->Slot = 4;
    busy->Slot = 5;

    ioBar->Resources.Bars[0] = small;
    ioBar->Resources.Bars[2] = port;
    memoryBar->Resources.Bars[0] = large;
    memoryBar->Resources.Bars[1] = small;
    bridge->Resources.Bars[0] = large;
    behind->Resources.Bars[0] = small;
    served->Resources.Bars[0] = large;
    served->Handler = &g_forbiddenHandler;
    served->AttachmentStatus = OS_EBUSY;
    busy->Handler = &g_busyHandler;
    busy->AttachmentStatus = OS_EBUSY;

    memset(g_unplacedConfig, 0, sizeof(g_unplacedConfig));
    for (unsigned int slot = 0; slot < 8; slot++) {
        g_unplacedConfig[slot][1] = PCI_COMMAND_PORTIO | PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER;
    }
    g_unplacedConfig[2][PCI_BRIDGE_MEMORY_BASE_OFFSET / 4] = 0xc010c010;
    // memoryBar has an MSI-X capability with one entry in BAR1.
    g_unplacedConfig[1][1] |= 0x100000;
    g_unplacedConfig[1][0x34 / 4] = 0x40;
    g_unplacedConfig[1][0x40 / 4] = 0x11;
    g_unplacedConfig[1][0x44 / 4] = 0x1;
    g_unplacedConfig[1][0x48 / 4] = 0x801;

    original = host->Operations;
    host->Operations = &operations;
    host->Firmware = &firmware;
    CHECK(PciHostLoadDtWindows(host) == OS_EOK);

    // The first pass ends early for the busy handler. The second one runs the
    // assignment again and completes. Each of the five BARs without an address
    // has one error line for both passes together.
    g_busyAttaches = 0;
    g_diagnosticNeedle = "has no address, ";
    g_diagnosticMatches = 0;
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupRetry && result.Status == OS_EBUSY);
    CHECK(g_diagnosticMatches == 5);
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupComplete && result.Status == OS_EOK);
    CHECK(g_diagnosticMatches == 5);
    CHECK(served->Attachment == NULL && served->AttachmentStatus == OS_ENOTSUPPORTED);
    g_diagnosticNeedle = NULL;

    // Every function is published. The BARs with an address are there, and
    // the others are missing.
    CHECK(ioBar->DeviceId != UUID_INVALID && memoryBar->DeviceId != UUID_INVALID);
    CHECK(bridge->DeviceId != UUID_INVALID && behind->DeviceId != UUID_INVALID && served->DeviceId != UUID_INVALID);
    CHECK(ioBar->PublishedIo[0].Type == DeviceIoMemoryBased && ioBar->PublishedIo[2].Type == DeviceIoInvalid);
    CHECK(memoryBar->PublishedIo[0].Type == DeviceIoInvalid && memoryBar->PublishedIo[1].Type == DeviceIoMemoryBased);
    CHECK(behind->PublishedIo[0].Type == DeviceIoInvalid);

    // The resources request of a driver answers the same. The fixture registers
    // I/O without an ID, so the test gives the present one an ID until the end.
    memoryBar->PublishedIo[1].Id = 77;
    CHECK(__PciBusControl(memoryBar, 700, OSIOCTLREQUEST_DEVICE_RESOURCES, &resources, sizeof(resources)) == OS_EOK);
    CHECK(resources.Count == 1 && resources.Registers[0].Id == 77);
    CHECK(__PciBusControl(behind, 700, OSIOCTLREQUEST_DEVICE_RESOURCES, &resources, sizeof(resources)) == OS_EOK);
    CHECK(resources.Count == 0);

    // The decoding of the kind that has a BAR without an address is off, and
    // the other kind is as firmware left it.
    CHECK(__UnplacedCommand(ioBar) == (PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER));
    CHECK(__UnplacedCommand(memoryBar) == (PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));
    CHECK(__UnplacedCommand(bridge) == (PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));
    CHECK(__UnplacedCommand(behind) == (PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));
    CHECK(__UnplacedCommand(served) == (PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));

    // A driver that needs memory only gets it. I/O is refused and changes
    // nothing, alone or together with memory.
    CHECK(__UnplacedControl(ioBar, DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_ENABLE) == OS_EOK);
    CHECK(__UnplacedCommand(ioBar) == PCI_COMMAND_MMIO);
    CHECK(__UnplacedControl(ioBar, DEVICEMANAGER_IOCTL_IO_ENABLE) == OS_ENOTSUPPORTED);
    CHECK(__UnplacedControl(ioBar, DEVICEMANAGER_IOCTL_IO_ENABLE | DEVICEMANAGER_IOCTL_MMIO_ENABLE) == OS_ENOTSUPPORTED);
    CHECK(__UnplacedCommand(ioBar) == PCI_COMMAND_MMIO);
    CHECK(__UnplacedStage(ioBar, DeviceStart) == OS_EOK);
    CHECK(__UnplacedCommand(ioBar) == (PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER));

    // Memory is refused for the other function, by the bus control and by the
    // two stages that turn it on. A stop goes through and turns bus mastering
    // off, with memory decoding still off.
    CHECK(__UnplacedControl(memoryBar, DEVICEMANAGER_IOCTL_MMIO_ENABLE) == OS_ENOTSUPPORTED);
    CHECK(__UnplacedStage(memoryBar, DevicePrepare) == OS_ENOTSUPPORTED);
    CHECK(__UnplacedStage(memoryBar, DeviceStart) == OS_ENOTSUPPORTED);
    CHECK(__UnplacedCommand(memoryBar) == (PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));
    CHECK(__UnplacedControl(memoryBar, DEVICEMANAGER_IOCTL_IO_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) == OS_EOK);
    CHECK((__UnplacedCommand(memoryBar) & 7) == (PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));
    CHECK(__UnplacedStage(memoryBar, DeviceStop) == OS_EOK);
    CHECK((__UnplacedCommand(memoryBar) & 7) == 0);

    // An MSI-X reservation would turn memory decoding on, so it is neither
    // offered nor accepted.
    memoryBar->InterruptControllerId = 91;
    CHECK(__PciBusControl(memoryBar, 700, OSIOCTLREQUEST_PCI_INTERRUPT_QUERY, &support, sizeof(support)) == OS_EOK);
    CHECK(support.MsixCapacity == 1 && !(support.Strategies & INTERRUPT_STRATEGY_MSIX));
    CHECK(__PciBusControl(memoryBar, 700, OSIOCTLREQUEST_PCI_INTERRUPT, &reserve, sizeof(reserve)) == OS_ENOTSUPPORTED);
    CHECK(memoryBar->Msix == NULL && (__UnplacedCommand(memoryBar) & 7) == 0);
    memoryBar->PublishedIo[1].Id = UUID_INVALID;

    // A driver that ended leaves both kinds off.
    __PciDriverLost(ioBar);
    CHECK((__UnplacedCommand(ioBar) & 7) == 0);

    host->Firmware = NULL;
    host->Operations = original;
    CHECK(PciHostDestroy(host) == OS_EOK);
    puts("PCI publication: BARs without an address, their decoding and a repeated startup passed");
}
