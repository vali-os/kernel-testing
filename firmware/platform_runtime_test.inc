#include <os/types/interrupt_controller.h>
#include <ddk/interrupts/bus.h>
/* Kernel boundary model; kernel identity and attach semantics have separate tests. */
static oserr_t g_nativeCloseStatus;
static oserr_t g_nativeAttachStatus;
static unsigned int g_nativeLineResolves;
static unsigned int g_dependencyAcquires;
static unsigned int g_dependencyReleases;
static unsigned int g_dependencyFailAcquire;
static int g_dependencyFailRelease;

// An L2 controller that the kernel model has registered as a cascade
// controller, the way kernel/arch/aarch64/rpi/brcm-l2.c registers one: its ID
// is the phandle, and its lines are counted from 0. Phandle 0 means none.
// Line and Flags are what the attach request must carry for it.
static struct {
    uint32_t     Phandle;
    uint32_t     Line;
    unsigned int Flags;
    unsigned int Resolves;
    unsigned int Attaches;
} g_nativeCascade;

oserr_t DeviceInterruptLineSourceResolve(const InterruptLineSourceIdentity_t* identity, uuid_t* id)
{
    g_nativeLineResolves++;
    if (g_nativeCascade.Phandle != 0 && identity->FirmwareController == g_nativeCascade.Phandle) {
        CHECK(identity->Version == 1 && identity->Line == g_nativeCascade.Line);
        g_nativeCascade.Resolves++;
        *id = g_nativeCascade.Phandle;
        return OS_EOK;
    }
    if (identity->Version != 1 ||
        identity->FirmwareController != 1 || identity->Line < 32 || identity->Line >= 96) {
        return OS_ENOTSUPPORTED;
    }
    *id = 1;
    return OS_EOK;
}
oserr_t DeviceInterruptBusAttach(const struct InterruptBusAttachRequest* request)
{
    if (g_nativeCascade.Phandle != 0 && request->ControllerID == g_nativeCascade.Phandle) {
        CHECK(request->Count == 1 && request->Line == g_nativeCascade.Line);
        CHECK(request->LineFlags == g_nativeCascade.Flags);
        CHECK(request->Vectors[0].Completion == UUID_INVALID);
        g_nativeCascade.Attaches++;
        return g_nativeAttachStatus;
    }
    CHECK(request->Count == 1 && request->ControllerID == 1);
    CHECK(request->Line == 72 || request->Line == 73);
    // The bus passes the flags of its line to the shared lease code, which
    // attaches with them. Line 72 is level-high, line 73 rising-edge.
    CHECK(request->LineFlags == (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_SHAREABLE | (request->Line == 72 ? INTERRUPT_ACPICONFORM_TRIGGERMODE : 0)));
    CHECK(request->Vectors[0].Completion == UUID_INVALID);
    return g_nativeAttachStatus;
}
oserr_t DeviceInterruptBusClose(uuid_t allocation, uuid_t principal, uuid_t device)
{
    CHECK(allocation && principal && device);
    return g_nativeCloseStatus;
}
oserr_t DeviceInterruptBusStatus(uuid_t allocation, uuid_t principal, uuid_t device)
{
    CHECK(allocation && principal && device);
    return OS_EOK;
}

static oserr_t __DependencyAcquire(void* context, const struct FdtPlatformDependency* dependency, void** token)
{
    CHECK(__DependencyLockHeld());
    CHECK(dependency->Kind == (enum FdtPlatformDependencyKind)g_dependencyAcquires);
    g_dependencyAcquires++;
    if (g_dependencyAcquires == g_dependencyFailAcquire) {
        return OS_EUNKNOWN;
    }
    *token = (void*)(uintptr_t)(dependency->Kind + 1);
    return OS_EOK;
}
static oserr_t __DependencyRelease(void* context, void* token)
{
    CHECK(__DependencyLockHeld());
    if (g_dependencyFailRelease) {
        return OS_EBUSY;
    }
    CHECK((uintptr_t)token == g_dependencyAcquires - g_dependencyReleases -
        (g_dependencyFailAcquire != 0));
    g_dependencyReleases++;
    return OS_EOK;
}
static const struct DmDependencyOperations g_testDependencyOperations = {
    .Acquire = __DependencyAcquire, .Release = __DependencyRelease
};

// Fault injection changes cached records only inside this fixture and restores
// each before returning. Production callers hold immutable borrowed records.
static void __NativeFirmwareFailures(struct PlatformBus* bus, struct PlatformEntry* entry)
{
    struct FdtResources* node = (void*)FdtTreeNode(bus->Tree, entry->Firmware.FirmwareNode);
    struct FdtResources* parent = (void*)FdtTreeParent(bus->Tree, node->NodeOffset);
    struct FdtResources savedNode = *node;
    struct FdtResources savedParent = *parent;
    struct FdtResources provider;
    struct FdtResources* clock;
    FdtDmaMap_t map;
    FdtDmaMap_t before;
    DmDmaDescription_t description;
    DmDmaDescription_t savedDescription;
    struct FdtPlatformDependencies dependencies;
    struct FdtPlatformDependencies savedDependencies;
    const uint8_t reference[] = { 0, 0, 0, 100, 0, 0, 0, 22 };
    struct FdtProperty property = { "iommus", reference, 4 };
    struct PlatformEntry missing;
    const uint8_t hertz[] = { 0x01, 0x6e, 0x36, 0x00 };
    const uint8_t zeroHertz[] = { 0, 0, 0, 0 };
    struct FdtProperty fixedProperties[] = {
        { "compatible", (const uint8_t*)"fixed-clock", 12 },
        { "clock-frequency", hertz, 4 }
    };
    struct FdtNode fixedClock = { .Name = "oscillator", .Properties = fixedProperties, .PropertyCount = 2 };
    uint32_t rate = 7;

    memset(&map, 0xa5, sizeof(map));
    before = map;
    parent->DmaRanges = NULL;
    parent->DmaRangesLength = 0;
    memset(&description, 0xa5, sizeof(description));
    savedDescription = description;
    CHECK(PlatformDescribeDma(entry, &description) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&description, &savedDescription, sizeof(description)));
    CHECK(entry->DmaReferences == 0);
    CHECK(FdtPlatformDma(bus->Tree, node->NodeOffset, &map) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&map, &before, sizeof(map)));
    *parent = savedParent;
    parent->DmaRangesLength--;
    CHECK(FdtPlatformDma(bus->Tree, node->NodeOffset, &map) == OS_EINVALPARAMS);
    CHECK(!memcmp(&map, &before, sizeof(map)));
    *parent = savedParent;
    parent->View.Properties = &property;
    parent->View.PropertyCount = 1;
    CHECK(FdtPlatformDma(bus->Tree, node->NodeOffset, &map) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&map, &before, sizeof(map)));
    *parent = savedParent;
    node->View.Properties = &property;
    node->View.PropertyCount = 1;
    CHECK(FdtPlatformDma(bus->Tree, node->NodeOffset, &map) == OS_ENOTSUPPORTED);
    // An IOMMU-backed platform node answers PlatformDescribeDma as translated.
    {
        uint32_t              phandle = 0;
        enum DmDmaCachePolicy policy = DmDmaCacheUnknown;
        struct FdtProperty    coherentProps[] = {
            { "iommus", reference, 4 },
            { "dma-coherent", reference, 0 }
        };

        node->Phandle = 0;
        CHECK(FdtPlatformTranslatedDma(bus->Tree, node->NodeOffset, &phandle, &policy) == OS_ENOTSUPPORTED);
        node->Phandle = 77;
        CHECK(PlatformDescribeDma(entry, &description) == OS_EOK);
        CHECK(description.RouteKind == DmDmaRouteKindTranslated &&
              description.RequesterKind == DmDmaRequesterDeviceTree &&
              description.Segment == 0 && description.RequesterId == 77 &&
              description.AddressLimit == UINT64_MAX &&
              description.CachePolicy == DmDmaCacheNonCoherent &&
              description.Map.Count == 0 && description.RootWindowCount == 0);

        node->View.Properties = coherentProps;
        node->View.PropertyCount = 2;
        CHECK(PlatformDescribeDma(entry, &description) == OS_EOK);
        CHECK(description.RouteKind == DmDmaRouteKindTranslated &&
              description.RequesterKind == DmDmaRequesterDeviceTree &&
              description.RequesterId == 77 &&
              description.CachePolicy == DmDmaCacheCoherent);
    }
    *node = savedNode;
    {
        uint32_t              phandle = 0;
        enum DmDmaCachePolicy policy = DmDmaCacheUnknown;
        CHECK(FdtPlatformTranslatedDma(bus->Tree, node->NodeOffset, &phandle, &policy) == OS_ENOENT);
    }

    memset(&dependencies, 0xa5, sizeof(dependencies));
    savedDependencies = dependencies;
    property.Name = "assigned-clocks";
    node->View.Properties = &property;
    node->View.PropertyCount = 1;
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&dependencies, &savedDependencies, sizeof(dependencies)));
    *node = savedNode;
    CHECK(FdtFindResources(bus->Tree, 10, &provider) == OS_EOK);
    clock = (void*)FdtTreeNode(bus->Tree, provider.NodeOffset);
    clock->Disabled = 1;
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_ENOENT);
    CHECK(!memcmp(&dependencies, &savedDependencies, sizeof(dependencies)));
    clock->Disabled = 0;
    property.Name = "clocks";
    property.Length = sizeof(reference);
    parent->View.Properties = &property;
    parent->View.PropertyCount = 1;
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_EOK);
    CHECK(dependencies.Count == 2 && dependencies.Entries[0].Arguments[0] == 22);
    CHECK(dependencies.Entries[1].Fixed);
    *parent = savedParent;

    // Every user of a fixed clock reads its rate through one function. The
    // rate comes from "clock-frequency". A rate of zero, a malformed or
    // missing property and a node of another kind give no rate.
    CHECK(FdtFixedClockRate(&fixedClock, &rate) == OS_EOK && rate == 24000000);
    rate = 7;
    fixedProperties[1].Value = zeroHertz;
    CHECK(FdtFixedClockRate(&fixedClock, &rate) == OS_EINVALPARAMS && rate == 7);
    fixedProperties[1].Value = hertz;
    fixedProperties[1].Length = 3;
    CHECK(FdtFixedClockRate(&fixedClock, &rate) == OS_EINVALPARAMS && rate == 7);
    fixedProperties[1].Length = 4;
    fixedClock.PropertyCount = 1;
    CHECK(FdtFixedClockRate(&fixedClock, &rate) == OS_EINVALPARAMS && rate == 7);
    fixedClock.PropertyCount = 2;
    fixedProperties[0].Value = (const uint8_t*)"gated-clock";
    CHECK(FdtFixedClockRate(&fixedClock, &rate) == OS_ENOENT && rate == 7);

    // A list of pin state names must hold "default", and every name in it
    // must be complete. The plan decoder refuses the device otherwise.
    memset(&dependencies, 0xa5, sizeof(dependencies));
    savedDependencies = dependencies;
    property = (struct FdtProperty) { "pinctrl-names", (const uint8_t*)"sleep", 6 };
    node->View.Properties = &property;
    node->View.PropertyCount = 1;
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_ENOTSUPPORTED);
    property.Length = 5;
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_EINVALPARAMS);
    property = (struct FdtProperty) { "pinctrl-names", (const uint8_t*)"\0default", 9 };
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_EINVALPARAMS);
    CHECK(!memcmp(&dependencies, &savedDependencies, sizeof(dependencies)));
    *node = savedNode;

    // The Ethernet check before DevicePrepare looks the device's node up in
    // the tree. A record that names no node is refused before anything is
    // read from it.
    missing = *entry;
    missing.Firmware.FirmwareNode = UINT32_MAX;
    CHECK(PlatformEthernetCheckPrepare(&missing) == OS_ENOENT);
    CHECK(PlatformEthernetCheckPrepare(entry) == OS_EOK);
}

static void
__NativeInterruptPendingClose(
    _In_ struct PlatformEntry* entry)
{
    const oserr_t rejections[] = { OS_EPERMISSIONS, OS_ENOTSUPPORTED };
    struct DeviceInterruptSourceRequest request;
    enum DeviceStage activation = DeviceStop;
    unsigned int i;

    for (i = 0; i < sizeof(rejections) / sizeof(rejections[0]); i++) {
        request = (struct DeviceInterruptSourceRequest) {
            .Operation = DeviceInterruptSourceReserve, .Allocation = 601 + i, .Index = 1
        };
        // A group update can report busy before validating its owner or kind.
        // Keep the uncertain lease until a later Close can give a final answer.
        g_nativeAttachStatus = g_nativeCloseStatus = OS_EBUSY;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &request, sizeof(request)) == OS_EUNKNOWN);
        CHECK(entry->Interrupts[1].Allocation == request.Allocation);
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
            &activation, sizeof(activation)) == OS_EBUSY);
        request.Operation = DeviceInterruptSourceRelease;
        request.Index = 0;
        g_nativeCloseStatus = rejections[i];
        CHECK(DmHandleIoctl(2, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &request, sizeof(request)) == OS_EPERMISSIONS);
        CHECK(entry->Interrupts[1].Allocation == request.Allocation);
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &request, sizeof(request)) == OS_EOK);
        CHECK(entry->Interrupts[1].Allocation == UUID_INVALID);

        // A confirmed attachment must retain ownership on the same errors.
        // Reusing the source also proves that the pending lease was removed.
        request.Operation = DeviceInterruptSourceReserve;
        request.Index = 1;
        g_nativeAttachStatus = g_nativeCloseStatus = OS_EOK;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &request, sizeof(request)) == OS_EOK);
        request.Operation = DeviceInterruptSourceRelease;
        request.Index = 0;
        g_nativeCloseStatus = rejections[i];
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &request, sizeof(request)) == rejections[i]);
        CHECK(entry->Interrupts[1].Allocation == request.Allocation);
        g_nativeCloseStatus = OS_EOK;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &request, sizeof(request)) == OS_EOK);
    }
}

static void __NativeRuntime(struct PlatformBus* bus, struct PlatformEntry* entry)
{
    struct DeviceInterruptSourceQuery support = { .Index = 1 };
    struct DeviceInterruptSourceRequest irq = { .Operation = DeviceInterruptSourceReserve,
        .Allocation = 501, .Index = 1 };
    struct DeviceInterruptSourceRequest other;
    struct DmDmaLease* lease = NULL;
    const struct DmDmaDescription* dma;
    DmDmaDescription_t staticDma;
    enum DeviceStage activation = DeviceStart;

    __NativeFirmwareFailures(bus, entry);
    // Static firmware routing is readable before clock/power preparation. It
    // must not create preparation state or an active DMA reference.
    CHECK(!DmConsumerIsPrepared(&entry->Consumer) && entry->DmaReferences == 0);
    CHECK(DmDeviceDescribeDma(entry->DeviceId, &staticDma) == OS_EOK);
    CHECK(!DmConsumerIsPrepared(&entry->Consumer) && entry->DmaReferences == 0);
    CHECK(staticDma.DeviceId == entry->DeviceId && staticDma.HostId == bus->DeviceId);
    CHECK(staticDma.AddressLimit == UINT64_MAX && staticDma.CachePolicy == DmDmaCacheNonCoherent);
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &support, sizeof(support)) == OS_EBUSY);
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EBUSY);
    activation = DevicePrepare;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(DmHandleIoctl(2, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EPERMISSIONS);
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 2, &lease) == OS_EPERMISSIONS && lease == NULL);
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EOK);
    dma = DmDmaLeaseGetDescription(lease);
    CHECK(dma->HostId == bus->DeviceId && dma->CachePolicy == DmDmaCacheNonCoherent);
    CHECK(dma->AddressLimit == staticDma.AddressLimit);
    CHECK(memcmp(&dma->Map, &staticDma.Map, sizeof(staticDma.Map)) == 0);
    CHECK(dma->Map.Count == 1 && dma->Map.Ranges[0].PhysicalBase == 0);
    CHECK(dma->Map.Ranges[0].DeviceBase == 0x40000000 && dma->Map.Ranges[0].Length == 0x10000000);
    CHECK(PlatformBusDestroy(bus) == OS_EBUSY && bus->State == PlatformBusActive);
    activation = DeviceStop;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EBUSY);
    DmDmaLeaseRelease(&lease);
    CHECK(entry->DmaReferences == 0);
    // A release without a reference is logged and leaves the count at zero.
    PlatformReleaseDma(entry);
    CHECK(entry->DmaReferences == 0);
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &support, sizeof(support)) == OS_EOK);
    CHECK(support.Index == 1 && support.Line.Line == 73);
    CHECK(support.Kind == InterruptSourceFixedLine);
    CHECK(support.ControllerID == 1);
    CHECK(!(support.Line.AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE));
    support = (struct DeviceInterruptSourceQuery) { .Index = 0 };
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &support, sizeof(support)) == OS_EOK);
    CHECK(support.Line.Line == 72 && (support.Line.AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE));
    __NativeInterruptPendingClose(entry);
    g_nativeAttachStatus = OS_EUNKNOWN;
    g_nativeCloseStatus = OS_EBUSY;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &irq, sizeof(irq)) == OS_EUNKNOWN);
    activation = DeviceStop;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EBUSY);
    g_nativeAttachStatus = g_nativeCloseStatus = OS_EOK;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &irq, sizeof(irq)) == OS_EOK);
    // The shared lease checks run after the prepare checks of the bus. A
    // second allocation can't take the held source, and the held allocation
    // can't take a second source.
    other = irq;
    other.Allocation = 502;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &other, sizeof(other)) == OS_EBUSY);
    other = irq;
    other.Index = 0;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &other, sizeof(other)) == OS_EINVALPARAMS);
    CHECK(DmHandleIoctl(2, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &irq, sizeof(irq)) == OS_EPERMISSIONS);
    irq.Operation = DeviceInterruptSourceRelease;
    irq.Index = 0;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &irq, sizeof(irq)) == OS_EOK);
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
}

// Devices behind a Broadcom L2 interrupt controller keep their decoded
// controller phandle, bit index and trigger mode, and rely on kernel line
// resolution (DeviceInterruptLineSourceResolve) to reject unrouted controllers
// while routable GIC sources at other indices keep working.
static void
__NativeUnsupportedInterrupts(
    _In_ struct PlatformEntry* l2Device,
    _In_ struct PlatformEntry* mixedDevice)
{
    struct DeviceInterruptSourceQuery   query;
    struct DeviceInterruptSourceQuery   saved;
    struct DeviceInterruptSourceRequest request;
    enum DeviceStage                    stage = DevicePrepare;
    unsigned int                        resolves;

    CHECK(l2Device->Firmware.InterruptCount == 1);
    CHECK(l2Device->Firmware.Interrupts[0].Controller == 103);
    CHECK(l2Device->Firmware.Interrupts[0].Number == 5);
    CHECK(l2Device->Firmware.Interrupts[0].Type == 4);
    CHECK(l2Device->Firmware.Pending == (PLATFORM_DEVICE_PENDING_ACTIVATION |
        PLATFORM_DEVICE_PENDING_DMA | PLATFORM_DEVICE_PENDING_INTERRUPTS));

    CHECK(DmHandleIoctl(1, l2Device->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);

    memset(&query, 0, sizeof(query));
    saved = query;
    resolves = g_nativeLineResolves;
    CHECK(DmHandleIoctl(1, l2Device->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &query, sizeof(query)) == OS_ENOTSUPPORTED);
    CHECK(memcmp(&query, &saved, sizeof(query)) == 0);
    CHECK(g_nativeLineResolves == resolves + 1);

    request = (struct DeviceInterruptSourceRequest) {
        .Operation = DeviceInterruptSourceReserve,
        .Allocation = 701,
        .Index = 0
    };
    CHECK(DmHandleIoctl(2, l2Device->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_EPERMISSIONS);
    resolves = g_nativeLineResolves;
    CHECK(DmHandleIoctl(1, l2Device->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_ENOTSUPPORTED);
    CHECK(g_nativeLineResolves == resolves + 1);
    CHECK(l2Device->Interrupts[0].State == DmInterruptLeaseFree);

    stage = DeviceStop;
    CHECK(DmHandleIoctl(1, l2Device->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);

    // A mixed device keeps index 0 on the edge L2 controller and index 1 on the GIC.
    CHECK(mixedDevice->Firmware.InterruptCount == 2);
    CHECK(mixedDevice->Firmware.Interrupts[0].Controller == 104);
    CHECK(mixedDevice->Firmware.Interrupts[0].Number == 7);
    CHECK(mixedDevice->Firmware.Interrupts[0].Type == 1);
    CHECK(mixedDevice->Firmware.Interrupts[1].Controller == 1);
    CHECK(mixedDevice->Firmware.Interrupts[1].Number == 72);
    CHECK(mixedDevice->Firmware.Interrupts[1].Type == 4);
    CHECK(mixedDevice->Firmware.Pending == (PLATFORM_DEVICE_PENDING_ACTIVATION |
        PLATFORM_DEVICE_PENDING_DMA | PLATFORM_DEVICE_PENDING_INTERRUPTS));

    stage = DevicePrepare;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);

    memset(&query, 0, sizeof(query));
    resolves = g_nativeLineResolves;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &query, sizeof(query)) == OS_ENOTSUPPORTED);
    CHECK(g_nativeLineResolves == resolves + 1);

    query = (struct DeviceInterruptSourceQuery) { .Index = 1 };
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &query, sizeof(query)) == OS_EOK);
    CHECK(query.Index == 1 && query.ControllerID == 1 && query.Line.Line == 72);

    request = (struct DeviceInterruptSourceRequest) {
        .Operation = DeviceInterruptSourceReserve,
        .Allocation = 702,
        .Index = 0
    };
    resolves = g_nativeLineResolves;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_ENOTSUPPORTED);
    CHECK(g_nativeLineResolves == resolves + 1);

    g_nativeAttachStatus = g_nativeCloseStatus = OS_EOK;
    request.Index = 1;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_EOK);
    request.Operation = DeviceInterruptSourceRelease;
    request.Index = 0;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_EOK);

    stage = DeviceStop;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);
}

// Reserves and releases one source behind an L2 controller that the kernel
// model accepts (g_nativeCascade). The query result and the attach request
// carry the controller phandle and the bit unchanged.
static void
__NativeCascadeSource(
    _In_ struct PlatformEntry* device,
    _In_ uint32_t              index,
    _In_ uuid_t                allocation)
{
    struct DeviceInterruptSourceQuery   query = { .Index = index };
    struct DeviceInterruptSourceRequest request = {
        .Operation = DeviceInterruptSourceReserve,
        .Allocation = allocation,
        .Index = index
    };
    unsigned int                        resolves = g_nativeCascade.Resolves;
    unsigned int                        attaches = g_nativeCascade.Attaches;

    CHECK(DmHandleIoctl(1, device->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &query, sizeof(query)) == OS_EOK);
    CHECK(query.Index == index && query.Kind == InterruptSourceFixedLine);
    CHECK(query.ControllerID == g_nativeCascade.Phandle);
    CHECK(query.Line.Line == (int)g_nativeCascade.Line && query.Line.Pin == INTERRUPT_NONE);
    CHECK(query.Line.AcpiConform == g_nativeCascade.Flags);
    CHECK(g_nativeCascade.Resolves == resolves + 1);

    CHECK(DmHandleIoctl(1, device->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_EOK);
    CHECK(g_nativeCascade.Resolves == resolves + 2 && g_nativeCascade.Attaches == attaches + 1);
    CHECK(device->Interrupts[index].State == DmInterruptLeaseAttached);

    request.Operation = DeviceInterruptSourceRelease;
    CHECK(DmHandleIoctl(1, device->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_EOK);
    CHECK(device->Interrupts[index].State == DmInterruptLeaseFree);
}

// The devices of __NativeUnsupportedInterrupts once the kernel has registered
// their L2 controllers as cascade controllers. deviced changes nothing on the
// way: the kernel adds the first line of the controller itself.
static void
__NativeCascadeInterrupts(
    _In_ struct PlatformEntry* l2Device,
    _In_ struct PlatformEntry* mixedDevice)
{
    enum DeviceStage stage = DevicePrepare;

    g_nativeAttachStatus = g_nativeCloseStatus = OS_EOK;

    // Bit 5 of the level controller (brcm,bcm7271-l2-intc, phandle 103).
    CHECK(DmHandleIoctl(1, l2Device->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);
    g_nativeCascade.Phandle = 103;
    g_nativeCascade.Line = 5;
    g_nativeCascade.Flags = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_SHAREABLE | INTERRUPT_ACPICONFORM_TRIGGERMODE;
    __NativeCascadeSource(l2Device, 0, 711);
    stage = DeviceStop;
    CHECK(DmHandleIoctl(1, l2Device->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);

    // Bit 7 of the edge controller (brcm,l2-intc, phandle 104), next to a
    // GIC line on the same device.
    stage = DevicePrepare;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);
    g_nativeCascade.Phandle = 104;
    g_nativeCascade.Line = 7;
    g_nativeCascade.Flags = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_SHAREABLE;
    __NativeCascadeSource(mixedDevice, 0, 712);
    stage = DeviceStop;
    CHECK(DmHandleIoctl(1, mixedDevice->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);
    g_nativeCascade.Phandle = 0;
}

// The test owners serve every kind of dependency their node is named for.
// The owner list keys an owner by node and kind, so a test owner registers
// once for each of these kinds, with the same operations.
static const enum FdtPlatformDependencyKind g_testOwnerKinds[] = {
    FdtPlatformPower, FdtPlatformSupply, FdtPlatformClock, FdtPlatformReset, FdtPlatformPins, FdtPlatformPhy
};
#define TEST_OWNER_KIND_COUNT (sizeof(g_testOwnerKinds) / sizeof(g_testOwnerKinds[0]))

// Registers operations for every kind of g_testOwnerKinds on node. Either all
// registrations are made or none. Expects the dependency lock to be held.
static oserr_t
__TestRegisterKinds(uint32_t node, const struct DmDependencyOperations* operations)
{
    oserr_t status;

    for (uint32_t i = 0; i < TEST_OWNER_KIND_COUNT; i++) {
        status = DmDependencyRegister(node, g_testOwnerKinds[i], operations, NULL);
        if (status != OS_EOK) {
            while (i-- > 0) {
                CHECK(DmDependencyUnregister(node, g_testOwnerKinds[i]) == OS_EOK);
            }
            return status;
        }
    }
    return OS_EOK;
}

// The tokens of every registration that __TestRegisterKinds made on node.
static uint32_t
__TestOwnerUsers(uint32_t node)
{
    uint32_t users = 0;

    for (uint32_t i = 0; i < TEST_OWNER_KIND_COUNT; i++) {
        users += DmDependencyUsers(node, g_testOwnerKinds[i]);
    }
    return users;
}

// Removes every registration that __TestRegisterKinds made on node. A token
// of any kind keeps all of them. Expects the dependency lock to be held.
static oserr_t
__TestUnregisterKinds(uint32_t node)
{
    oserr_t status;

    if (__TestOwnerUsers(node) != 0) {
        return OS_EBUSY;
    }
    for (uint32_t i = 0; i < TEST_OWNER_KIND_COUNT; i++) {
        status = DmDependencyUnregister(node, g_testOwnerKinds[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// Registers a test owner the way the owners inside deviced do: under the bus
// lock, and with the waiting devices released once the registration is done.
static oserr_t
__TestRegisterOwner(struct PlatformBus* bus, uint32_t node)
{
    oserr_t status;

    __TestLock(bus);
    status = __TestRegisterKinds(node, &g_testDependencyOperations);
    if (status == OS_EOK) {
        PlatformWaitingRelease(bus);
    }
    __TestUnlock(bus);
    return status;
}

static oserr_t
__TestUnregisterOwner(struct PlatformBus* bus, uint32_t node)
{
    oserr_t status;

    __TestLock(bus);
    status = __TestUnregisterKinds(node);
    __TestUnlock(bus);
    return status;
}

static oserr_t __KindOwnerAcquire(void* context, const struct FdtPlatformDependency* dependency, void** token)
{
    (void)context; (void)dependency;
    *token = (void*)(uintptr_t)1;
    return OS_EOK;
}
static oserr_t __KindOwnerRelease(void* context, void* token)
{
    (void)context; (void)token;
    return OS_EOK;
}
static const struct DmDependencyOperations g_kindOwnerOperations = {
    .Acquire = __KindOwnerAcquire, .Release = __KindOwnerRelease
};

// The owner list keys an owner by node and kind (dependency/owners.c). Two
// owners of different kinds on one node are each found only by their own
// kind, the same kind twice is refused, users are counted per registration,
// and removing one kind leaves the other.
static void __OwnerKindKey(uint32_t node)
{
    struct FdtPlatformDependency clock = { .Kind = FdtPlatformClock, .NodeOffset = node, .ArgumentCount = 1 };
    struct FdtPlatformDependency reset = { .Kind = FdtPlatformReset, .NodeOffset = node, .ArgumentCount = 1 };
    struct FdtPlatformDependency power = { .Kind = FdtPlatformPower, .NodeOffset = node, .ArgumentCount = 1 };
    struct DmDependencyOwner*    clockOwner;
    struct DmDependencyOwner*    resetOwner;
    int                          clockContext;
    int                          resetContext;

    DmDependencyLock();
    CHECK(DmDependencyRegister(node, FdtPlatformClock, &g_kindOwnerOperations, &clockContext) == OS_EOK);
    CHECK(DmDependencyRegister(node, FdtPlatformReset, &g_kindOwnerOperations, &resetContext) == OS_EOK);
    CHECK(DmDependencyRegister(node, FdtPlatformReset, &g_kindOwnerOperations, &clockContext) == OS_EEXISTS);

    clockOwner = DmDependencyFindOwner(&clock);
    resetOwner = DmDependencyFindOwner(&reset);
    CHECK(clockOwner != NULL && clockOwner->Context == &clockContext && clockOwner->Kind == FdtPlatformClock);
    CHECK(resetOwner != NULL && resetOwner->Context == &resetContext && resetOwner->Kind == FdtPlatformReset);
    CHECK(DmDependencyFindOwner(&power) == NULL);

    clockOwner->Users = 2;
    resetOwner->Users = 1;
    CHECK(DmDependencyUsers(node, FdtPlatformClock) == 2 && DmDependencyUsers(node, FdtPlatformReset) == 1);
    CHECK(DmDependencyUsers(node, FdtPlatformPower) == 0);
    CHECK(DmDependencyUnregister(node, FdtPlatformClock) == OS_EBUSY);
    clockOwner->Users = 0;
    CHECK(DmDependencyUnregister(node, FdtPlatformClock) == OS_EOK);
    CHECK(DmDependencyUnregister(node, FdtPlatformClock) == OS_ENOENT);
    CHECK(DmDependencyFindOwner(&clock) == NULL && DmDependencyFindOwner(&reset) == resetOwner);
    CHECK(DmDependencyUsers(node, FdtPlatformReset) == 1);
    resetOwner->Users = 0;
    CHECK(DmDependencyUnregister(node, FdtPlatformReset) == OS_EOK);
    CHECK(DmDependencyFindOwner(&reset) == NULL);
    DmDependencyUnlock();
}

static void __NativeDependencies(struct PlatformBus* bus, struct PlatformEntry* entry, uint32_t provider)
{
    enum DeviceStage activation = DevicePrepare;
    unsigned int failure;

    uint64_t rate;
    uint32_t microvolts;

    __OwnerKindKey(provider);

    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_ENOTSUPPORTED);
    // Every dependency has an owner node without callbacks, so the device waits.
    CHECK(entry->Binding == PlatformBindingWaiting && !DmDeviceIsBindable(entry->DeviceId));
    __ControllerJobsReset();
    CHECK(__TestRegisterOwner(bus, provider) == OS_EOK);
    CHECK(entry->Binding == PlatformBindingAllowed && g_controllerJobCount == 1);
    __ControllerJobsRun();
    CHECK(DmDeviceIsBindable(entry->DeviceId));
    CHECK(__TestRegisterOwner(bus, provider) == OS_EEXISTS);
    for (failure = 1; failure <= 6; failure++) {
        g_dependencyAcquires = g_dependencyReleases = 0;
        g_dependencyFailAcquire = failure;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
            &activation, sizeof(activation)) == OS_EUNKNOWN);
        CHECK(entry->Consumer.Preparation == NULL && g_dependencyReleases == failure - 1);
    }
    g_dependencyAcquires = g_dependencyReleases = g_dependencyFailAcquire = 0;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(g_dependencyAcquires == 6);
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EBUSY);

    // The owner leaves every optional operation NULL. deviced answers
    // OS_ENOTSUPPORTED for them. Plan order: power 0, supply 1, clock 2.
    __TestLock(bus);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 1, 2, &rate) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplySwitch(&entry->Consumer, 1, 1, 0) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplyVoltage(&entry->Consumer, 1, 1, &microvolts) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplySetVoltage(&entry->Consumer, 1, 1, 3300000, 3300000) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplySetVoltage(&entry->Consumer, 1, 1, 2, 1) == OS_EINVALPARAMS);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 1, 1, &rate) == OS_EINVALPARAMS);
    CHECK(DmConsumerPreparedSupplySwitch(&entry->Consumer, 1, 2, 1) == OS_EINVALPARAMS);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 2, 2, &rate) == OS_EPERMISSIONS);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 1, 99, &rate) == OS_EINVALPARAMS);
    __TestUnlock(bus);
    activation = DeviceStart;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    activation = DeviceStop;
    g_dependencyFailRelease = 1;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EBUSY);
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EBUSY);
    g_dependencyFailRelease = 0;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(g_dependencyReleases == 6);
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EOK);
}
