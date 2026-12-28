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

oserr_t DeviceInterruptLineSourceResolve(const InterruptLineSourceIdentity_t* identity, uuid_t* id,
    unsigned int* acpiConform)
{
    // The kernel returns 0 for a Device Tree line. The bus must not use it: the
    // queries and the attach below check the flags that the bus makes itself.
    CHECK(acpiConform != NULL);
    *acpiConform = 0;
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
// The answers of the next closes, in order, for the cases of a lost driver
// (__NativeDriverLost). After them, g_nativeCloseStatus answers again.
// g_nativeCloses counts every close, and g_nativeClosePrincipal is the
// process of the last one.
static oserr_t      g_nativeCloseAnswers[4];
static unsigned int g_nativeCloseAnswerCount;
static unsigned int g_nativeCloseAnswerNext;
static unsigned int g_nativeCloses;
static uuid_t       g_nativeClosePrincipal;

oserr_t DeviceInterruptBusClose(uuid_t allocation, uuid_t principal, uuid_t device)
{
    CHECK(allocation && principal && device);
    // A close is a kernel call: it runs without the dependency lock and
    // without any bus lock.
    CHECK(!__DependencyLockHeld() && !__BusLockHeld());
    g_nativeCloses++;
    g_nativeClosePrincipal = principal;
    if (g_nativeCloseAnswerNext < g_nativeCloseAnswerCount) {
        return g_nativeCloseAnswers[g_nativeCloseAnswerNext++];
    }
    return g_nativeCloseStatus;
}
oserr_t DeviceInterruptBusStatus(uuid_t allocation, uuid_t principal, uuid_t device)
{
    CHECK(allocation && principal && device);
    return OS_EOK;
}

// Run once by the next owner call, as another job: __NativeRequestGate uses
// it to send a request for a second device while the first one waits.
static void (*g_duringOwnerCall)(void);

static oserr_t __DependencyAcquire(void* context, const struct FdtPlatformDependency* dependency, void** token)
{
    void (*duringCall)(void) = g_duringOwnerCall;

    __CheckOwnerCallLocks(NULL);
    if (duringCall != NULL) {
        g_duringOwnerCall = NULL;
        __RunAsOtherJob(duringCall);
    }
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
    __CheckOwnerCallLocks(NULL);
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
    CHECK(!DmDeviceDmaInUse(entry->DeviceId));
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
        // Devices behind an IOMMU stay in one recovery group, that of the bus.
        CHECK(description.HostId == bus->DeviceId);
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
    // The assigned-clock properties are left to the device's driver. The
    // plan decodes, and holds no entry for them.
    property.Name = "assigned-clocks";
    node->View.Properties = &property;
    node->View.PropertyCount = 1;
    CHECK(FdtPlatformDependencies(bus->Tree, node->NodeOffset, &dependencies) == OS_EOK);
    for (uint32_t i = 0; i < dependencies.Count; i++) {
        CHECK(dependencies.Entries[i].Consumer != node->NodeOffset);
    }
    dependencies = savedDependencies;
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

// Two devices of one bus never share a DMA host. A device without an ID cannot
// name itself yet. It answers OS_EBUSY, and deviced asks again later.
static void __NativeOwnGroup(struct PlatformBus* bus, struct PlatformEntry* entry)
{
    struct PlatformEntry* other = __FindCompatible(bus, "test,l2-device");
    DmDmaDescription_t    description;
    uuid_t                saved = entry->DeviceId;

    CHECK(other != NULL && other != entry);
    CHECK(DmDeviceDescribeDma(other->DeviceId, &description) == OS_EOK);
    CHECK(description.HostId == other->DeviceId);
    CHECK(description.HostId != entry->DeviceId && description.HostId != bus->DeviceId);

    entry->DeviceId = UUID_INVALID;
    CHECK(PlatformDescribeDma(entry, &description) == OS_EBUSY);
    entry->DeviceId = saved;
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
    // must not create preparation state or a DMA lease.
    CHECK(!DmConsumerIsPrepared(&entry->Consumer) && !DmDeviceDmaInUse(entry->DeviceId));
    CHECK(DmDeviceDescribeDma(entry->DeviceId, &staticDma) == OS_EOK);
    CHECK(!DmConsumerIsPrepared(&entry->Consumer) && !DmDeviceDmaInUse(entry->DeviceId));
    // A device with a direct route is a recovery group of its own.
    CHECK(staticDma.DeviceId == entry->DeviceId && staticDma.HostId == entry->DeviceId);
    __NativeOwnGroup(bus, entry);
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
    CHECK(dma->HostId == entry->DeviceId && dma->CachePolicy == DmDmaCacheNonCoherent);
    CHECK(dma->AddressLimit == staticDma.AddressLimit);
    CHECK(memcmp(&dma->Map, &staticDma.Map, sizeof(staticDma.Map)) == 0);
    CHECK(dma->Map.Count == 1 && dma->Map.Ranges[0].PhysicalBase == 0);
    CHECK(dma->Map.Ranges[0].DeviceBase == 0x40000000 && dma->Map.Ranges[0].Length == 0x10000000);
    CHECK(PlatformBusDestroy(bus) == OS_EBUSY && bus->State == PlatformBusActive);
    activation = DeviceStop;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EBUSY);
    DmDmaLeaseRelease(&lease);
    CHECK(!DmDeviceDmaInUse(entry->DeviceId));
    // A second release of the empty slot leaves the count at zero.
    DmDmaLeaseRelease(&lease);
    CHECK(!DmDeviceDmaInUse(entry->DeviceId) && DmDeviceFindLocked(entry->DeviceId)->DmaLeases == 0);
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
    FdtPlatformPower, FdtPlatformSupply, FdtPlatformClock, FdtPlatformReset, FdtPlatformPins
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
    CHECK(entry->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(entry->DeviceId));
    __ControllerJobsReset();
    CHECK(__TestRegisterOwner(bus, provider) == OS_EOK);
    CHECK(entry->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 1);
    __ControllerJobsRun();
    CHECK(DmDeviceIsBindable(entry->DeviceId));
    CHECK(__TestRegisterOwner(bus, provider) == OS_EEXISTS);
    // Five entries: power, supply, clock, reset and pin state. "phys" gets
    // none, its driver handles it.
    for (failure = 1; failure <= 5; failure++) {
        g_dependencyAcquires = g_dependencyReleases = 0;
        g_dependencyFailAcquire = failure;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
            &activation, sizeof(activation)) == OS_EUNKNOWN);
        CHECK(entry->Consumer.Preparation == NULL && g_dependencyReleases == failure - 1);
    }
    g_dependencyAcquires = g_dependencyReleases = g_dependencyFailAcquire = 0;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(g_dependencyAcquires == 5);
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EBUSY);

    // The owner leaves every optional operation NULL. deviced answers
    // OS_ENOTSUPPORTED for them. Plan order: power 0, supply 1, clock 2.
    // Owner operations are called without the dependency lock and a bus lock.
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 1, 2, &rate) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplySwitch(&entry->Consumer, 1, 1, 0) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplyVoltage(&entry->Consumer, 1, 1, &microvolts) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplySetVoltage(&entry->Consumer, 1, 1, 3300000, 3300000) == OS_ENOTSUPPORTED);
    CHECK(DmConsumerPreparedSupplySetVoltage(&entry->Consumer, 1, 1, 2, 1) == OS_EINVALPARAMS);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 1, 1, &rate) == OS_EINVALPARAMS);
    CHECK(DmConsumerPreparedSupplySwitch(&entry->Consumer, 1, 2, 1) == OS_EINVALPARAMS);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 2, 2, &rate) == OS_EPERMISSIONS);
    CHECK(DmConsumerPreparedClockRate(&entry->Consumer, 1, 99, &rate) == OS_EINVALPARAMS);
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
    CHECK(g_dependencyReleases == 5);
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EOK);
}

/*
 * The request gate of the platform bus (DmConsumerRequestBegin and
 * DmConsumerRequestEnd): a request marks its device busy and runs without
 * the bus lock.
 */

// The devices of __NativeRequestGate. g_gateDevice is the one whose request
// waits for an owner, g_gateOther a second device of the same bus.
static struct PlatformBus*   g_gateBus;
static struct PlatformEntry* g_gateDevice;
static struct PlatformEntry* g_gateOther;
static unsigned int          g_gateOtherServed;
static unsigned int          g_gateOtherEnded;

// A second device of the bus is served while the first one's request waits
// for its owner. The first device stays busy, and its job holds neither the
// dependency lock nor the bus lock.
static void
__GateServeOther(void)
{
    struct DeviceFirmwareNodeRequest request = { 0 };

    CHECK(DmConsumerIsBusy(&g_gateDevice->Consumer));
    CHECK(!__SetAsideLockHeld(&g_dependencyLock) && !__SetAsideLockHeld(&g_gateBus->Lock));
    CHECK(DmHandleIoctl(1, g_gateOther->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE,
        &request, sizeof(request)) == OS_EOK);
    CHECK(!DmConsumerIsBusy(&g_gateOther->Consumer));
    g_gateOtherServed++;
}

// Ends the request that another job started for g_gateDevice, as that job
// would once its driver answered.
static void
__GateEndOther(void)
{
    CHECK(DmConsumerIsBusy(&g_gateDevice->Consumer));
    DmConsumerRequestEnd(&g_gateDevice->Consumer, &g_gateBus->Lock, &g_gateBus->Idle);
    g_gateOtherEnded++;
}

// Like __GateEndOther, but the bus starts its removal before the request ends.
static void
__GateEndOtherDuringRemoval(void)
{
    usched_mtx_lock(&g_gateBus->Lock);
    g_gateBus->State = PlatformBusRemoving;
    usched_mtx_unlock(&g_gateBus->Lock);
    __GateEndOther();
}

// Like __GateEndOther, for a waiting request that turns DMA on: that request
// keeps the DMA lock while it waits.
static void
__GateEndOtherUnderDmaLock(void)
{
    CHECK(__SetAsideLockHeld(&g_dmDmaLock) && !__SetAsideLockHeld(&g_gateBus->Lock));
    __GateEndOther();
}

// Starts a request for g_gateDevice as another job would, so the next request
// of the test finds the device busy.
static void
__GateStartOther(void)
{
    CHECK(DmConsumerRequestBegin(&g_gateDevice->Consumer, &g_gateBus->Lock, &g_gateBus->Idle,
        __PlatformCheckBus, g_gateDevice) == OS_EOK);
    CHECK(DmConsumerIsBusy(&g_gateDevice->Consumer));
}

static void __NativeRequestGate(struct PlatformBus* bus, struct PlatformEntry* entry,
    struct PlatformEntry* other, uint32_t provider)
{
    struct DeviceFirmwareNodeRequest node = { 0 };
    struct DmDmaDescription          dma;
    struct DmDmaLease*               lease = NULL;
    enum DeviceStage                 activation = DevicePrepare;
    DmDevice_t*                      registered;
    unsigned int                     waits;

    g_gateBus = bus;
    g_gateDevice = entry;
    g_gateOther = other;
    g_gateOtherServed = g_gateOtherEnded = 0;
    CHECK(__TestRegisterOwner(bus, provider) == OS_EOK);

    // The owner call of a prepare runs with the device busy and the bus lock
    // free, and a request for another device of the bus is served meanwhile.
    g_dependencyAcquires = g_dependencyReleases = g_dependencyFailAcquire = 0;
    g_duringOwnerCall = __GateServeOther;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(g_gateOtherServed == 1 && g_duringOwnerCall == NULL);
    CHECK(!DmConsumerIsBusy(&entry->Consumer) && DmConsumerIsPrepared(&entry->Consumer));

    // A second request for a busy device waits, and runs once the first has
    // ended.
    __GateStartOther();
    waits = g_idleWaits;
    g_onIdleWait = __GateEndOther;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE, &node, sizeof(node)) == OS_EOK);
    CHECK(g_idleWaits == waits + 1 && g_gateOtherEnded == 1 && g_onIdleWait == NULL);
    CHECK(!DmConsumerIsBusy(&entry->Consumer));

    // A request that turns DMA on waits with the DMA lock held.
    __GateStartOther();
    activation = DeviceStart;
    g_onIdleWait = __GateEndOtherUnderDmaLock;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(g_idleWaits == waits + 2 && g_gateOtherEnded == 2 && !DmConsumerIsBusy(&entry->Consumer));

    // DMA preparation does not wait for a busy device: it answers OS_EBUSY
    // and leaves no lease.
    __GateStartOther();
    CHECK(PlatformPrepareDma(entry, 1, &dma) == OS_EBUSY && !DmDeviceDmaInUse(entry->DeviceId));
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(!DmDeviceDmaInUse(entry->DeviceId));

    // A request woken after the bus started its removal is refused, and its
    // device stays idle.
    g_onIdleWait = __GateEndOtherDuringRemoval;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE, &node, sizeof(node)) == OS_EBUSY);
    CHECK(g_idleWaits == waits + 3 && g_gateOtherEnded == 3 && !DmConsumerIsBusy(&entry->Consumer));
    bus->State = PlatformBusActive;

    // The device is idle again after a request that failed: a bad buffer,
    // a refused caller, an owner that fails and a refused stop.
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE,
        &node, sizeof(node) - 1) == OS_EINVALPARAMS);
    CHECK(!DmConsumerIsBusy(&entry->Consumer));
    activation = DevicePrepare;
    CHECK(DmHandleIoctl(2, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EPERMISSIONS);
    CHECK(!DmConsumerIsBusy(&entry->Consumer));
    activation = DeviceStop;
    g_dependencyFailRelease = 1;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EBUSY);
    CHECK(!DmConsumerIsBusy(&entry->Consumer));
    g_dependencyFailRelease = 0;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);

    // Removal refuses a bus while a device request runs, also when the
    // device holds nothing else. The request holds its registry request
    // count, as a real one does.
    registered = DmDeviceFindLocked(entry->DeviceId);
    registered->ActiveRequests++;
    __GateStartOther();
    CHECK(PlatformBusDestroy(bus) == OS_EBUSY && bus->State == PlatformBusActive);
    __GateEndOther();
    registered->ActiveRequests--;

    activation = DevicePrepare;
    g_dependencyAcquires = g_dependencyReleases = 0;
    g_dependencyFailAcquire = 2;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EUNKNOWN);
    CHECK(!DmConsumerIsBusy(&entry->Consumer) && entry->Consumer.Preparation == NULL);
    g_dependencyAcquires = g_dependencyReleases = g_dependencyFailAcquire = 0;
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EOK);
}

/*
 * The cleanup after a driver whose process ended (__PlatformDriverLost in
 * requests/device.c). The device manager calls it once per device, with no
 * lock held, after every request of the driver has returned and its DMA
 * lease is released. The controller case is __ControllerDriverLost in
 * platform_controller_test.inc.
 */

// Log lines per level, kept by OSSysLogWrite in platform_bus_test.c.
static unsigned int g_logCounts[8];
static unsigned int __LogProblems(void);

// Runs DriverLost as the device manager does: through the operations of the
// bus, with no lock held before and none left held after.
static void
__LostRun(struct PlatformEntry* entry)
{
    CHECK(g_platformDeviceOperations.DriverLost != NULL);
    CHECK(g_lockCount == 0);
    g_lostConsumer = &entry->Consumer;
    g_platformDeviceOperations.DriverLost(entry);
    g_lostConsumer = NULL;
    CHECK(g_lockCount == 0 && !DmConsumerIsBusy(&entry->Consumer));
}

// Prepares a device for process 1 and reserves both of its interrupt lines.
static void
__LostPrepareWithLines(struct PlatformEntry* entry)
{
    struct DeviceInterruptSourceRequest irq = { .Operation = DeviceInterruptSourceReserve };
    enum DeviceStage                    activation = DevicePrepare;

    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    g_nativeAttachStatus = g_nativeCloseStatus = OS_EOK;
    for (uint32_t i = 0; i < 2; i++) {
        irq.Allocation = 801 + i;
        irq.Index = i;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
            &irq, sizeof(irq)) == OS_EOK);
    }
    CHECK(entry->Interrupts[0].Allocation == 801 && entry->Interrupts[1].Allocation == 802);
}

// Sets the answers of the next closes of the kernel model.
static void
__LostCloseAnswers(oserr_t first, oserr_t second)
{
    g_nativeCloseAnswers[0] = first;
    g_nativeCloseAnswers[1] = second;
    g_nativeCloseAnswerCount = 2;
    g_nativeCloseAnswerNext = 0;
    g_nativeCloses = 0;
}

// Ends the request that another job started for g_gateDevice, as that job
// would once its driver answered. The cleanup has not touched the device
// yet: it waits for this request.
static void
__LostEndOther(void)
{
    CHECK(DmConsumerIsPrepared(&g_gateDevice->Consumer));
    CHECK(PlatformInterruptsInUse(g_gateDevice, NULL) && g_nativeCloses == 0);
    __GateEndOther();
}

static void __NativeDriverLost(struct PlatformBus* bus, struct PlatformEntry* entry,
    struct PlatformEntry* dependent, uint32_t provider)
{
    struct DeviceInterruptSourceRequest irq = { .Operation = DeviceInterruptSourceRelease };
    enum DeviceStage                    activation;
    unsigned int                        errors;
    unsigned int                        waits;

    // Both lines are released with the process that holds them. The kernel
    // has removed the group of the first one with the ended process
    // (OS_ENOENT), which counts as released. Then the dependencies go. The
    // cleanup also runs while the bus is being removed, which refuses every
    // request.
    __LostPrepareWithLines(entry);
    __LostCloseAnswers(OS_ENOENT, OS_EOK);
    errors = g_logCounts[OSSYSLOGLEVEL_ERROR];
    bus->State = PlatformBusRemoving;
    __LostRun(entry);
    bus->State = PlatformBusActive;
    CHECK(g_nativeCloses == 2 && g_nativeClosePrincipal == 1);
    CHECK(!PlatformInterruptsInUse(entry, NULL));
    CHECK(entry->Consumer.Preparation == NULL && !DmConsumerIsPrepared(&entry->Consumer));
    CHECK(g_logCounts[OSSYSLOGLEVEL_ERROR] == errors);

    // A line whose close fails keeps its lease, and that is logged. The next
    // line is released anyway. The dependencies stay, because an interrupt
    // still uses the device.
    __LostPrepareWithLines(entry);
    __LostCloseAnswers(OS_EBUSY, OS_EOK);
    errors = g_logCounts[OSSYSLOGLEVEL_ERROR];
    __LostRun(entry);
    CHECK(g_nativeCloses == 2);
    CHECK(entry->Interrupts[0].Allocation == 801 && entry->Interrupts[0].State == DmInterruptLeaseAttached);
    CHECK(!DmInterruptLeaseInUse(&entry->Interrupts[1]));
    CHECK(entry->Consumer.Preparation != NULL);
    CHECK(g_logCounts[OSSYSLOGLEVEL_ERROR] > errors);
    g_nativeCloseAnswerCount = 0;
    irq.Allocation = 801;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL, &irq, sizeof(irq)) == OS_EOK);
    activation = DeviceStop;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);

    // The cleanup goes through the request gate: a request of the device that
    // still runs is waited for, and the cleanup runs after it.
    __LostPrepareWithLines(entry);
    __LostCloseAnswers(OS_EOK, OS_EOK);
    g_gateBus = bus;
    g_gateDevice = entry;
    g_gateOtherEnded = 0;
    __GateStartOther();
    waits = g_idleWaits;
    g_onIdleWait = __LostEndOther;
    __LostRun(entry);
    CHECK(g_idleWaits == waits + 1 && g_gateOtherEnded == 1 && g_onIdleWait == NULL);
    CHECK(g_nativeCloses == 2 && !PlatformInterruptsInUse(entry, NULL));
    CHECK(entry->Consumer.Preparation == NULL);
    g_nativeCloseAnswerCount = 0;

    // Every dependency of the plan is given back through its owner, whatever
    // process prepared it, and the supply choices of the driver end. A
    // dependency whose release fails keeps its token, and that is logged.
    CHECK(__TestRegisterOwner(bus, provider) == OS_EOK);
    g_dependencyAcquires = g_dependencyReleases = g_dependencyFailAcquire = 0;
    activation = DevicePrepare;
    CHECK(DmHandleIoctl(1, dependent->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    CHECK(g_dependencyAcquires == 5);
    g_dependencyFailRelease = 1;
    errors = g_logCounts[OSSYSLOGLEVEL_ERROR];
    __LostRun(dependent);
    CHECK(dependent->Consumer.Preparation != NULL && g_dependencyReleases == 0);
    CHECK(g_logCounts[OSSYSLOGLEVEL_ERROR] > errors);
    g_dependencyFailRelease = 0;
    dependent->Consumer.SupplyManaged = 1U << 1;
    dependent->Consumer.SupplyPrincipal = 1;
    __LostRun(dependent);
    CHECK(dependent->Consumer.Preparation == NULL && g_dependencyReleases == 5);
    CHECK(dependent->Consumer.SupplyManaged == 0 && dependent->Consumer.SupplyPrincipal == UUID_INVALID);
    CHECK(__TestUnregisterOwner(bus, provider) == OS_EOK);

    // The device manager releases the DMA lease before the cleanup. Should
    // the lease be left anyway, the dependencies stay, as DMA may
    // still need the clocks, and that is logged.
    activation = DevicePrepare;
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    DmDeviceFindLocked(entry->DeviceId)->DmaLeases = 1;
    errors = __LogProblems();
    __LostRun(entry);
    CHECK(entry->Consumer.Preparation != NULL && __LogProblems() > errors);
    DmDeviceFindLocked(entry->DeviceId)->DmaLeases = 0;
    __LostRun(entry);
    CHECK(entry->Consumer.Preparation == NULL);

    // A device that its driver left with nothing set up stays as it is.
    errors = __LogProblems();
    g_nativeCloses = 0;
    __LostRun(entry);
    CHECK(g_nativeCloses == 0 && entry->Consumer.Preparation == NULL);
    CHECK(__LogProblems() == errors);
}

// The bus operations of a platform device with a DMA preparation that lets
// other jobs run at chosen points. The registry has counted the lease by the
// time the bus is asked.
static struct DmDeviceBusOperations g_leaseOperations;
static struct PlatformEntry*        g_leaseDevice;
static oserr_t                      g_leaseStopStatus;

// Another job of the driver stops the device.
static void
__LeaseStop(void)
{
    enum DeviceStage activation = DeviceStop;

    g_leaseStopStatus = DmHandleIoctl(1, g_leaseDevice->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation));
    CHECK(!DmConsumerIsBusy(&g_leaseDevice->Consumer));
}

// The bus grants DMA, and the stop runs before the registry continues.
static oserr_t
__LeaseGrantThenStop(void* context, uuid_t principal, struct DmDmaDescription* description)
{
    oserr_t status = PlatformPrepareDma(context, principal, description);

    CHECK(status == OS_EOK && DmDeviceDmaInUse(g_leaseDevice->DeviceId));
    __RunAsOtherJob(__LeaseStop);
    return status;
}

// The stop runs between the count of the lease and the question to the bus.
static oserr_t
__LeaseStopThenGrant(void* context, uuid_t principal, struct DmDmaDescription* description)
{
    CHECK(DmDeviceDmaInUse(g_leaseDevice->DeviceId));
    __RunAsOtherJob(__LeaseStop);
    return PlatformPrepareDma(context, principal, description);
}

// The stop has marked the device busy when the bus is asked, so the bus
// refuses. The stop then finds the lease that was counted for this request.
static oserr_t
__LeaseRefusedDuringStop(void* context, uuid_t principal, struct DmDmaDescription* description)
{
    struct DmConsumerRequestRules rules;
    oserr_t                       status;

    __GateStartOther();
    status = PlatformPrepareDma(context, principal, description);
    PlatformRequestRules(g_leaseDevice, &rules);
    g_leaseStopStatus = rules.Stage.InUse(rules.Stage.Context) ? OS_EBUSY : OS_EOK;
    __GateEndOther();
    return status;
}

// The in-use answer of the platform bus, asked through this one so that the test
// sees the locks of the caller. The dependency layer asks without any lock held
// (InUse in dependency/consumer/consumer.h).
static unsigned int g_leaseIdleChecks;

static int
__LeaseInUse(void* context)
{
    struct DmConsumerRequestRules rules;

    CHECK(g_lockCount == 0 && DmConsumerIsBusy(&g_leaseDevice->Consumer));
    g_leaseIdleChecks++;
    PlatformRequestRules(g_leaseDevice, &rules);
    return rules.Stage.InUse(context);
}

// A stop of a device against its DMA leases. The stop is refused while a lease
// is held or a request for one runs, and a request that fails holds nothing up.
static void
__NativeDmaLeaseStop(struct PlatformBus* bus, struct PlatformEntry* entry)
{
    DmDevice_t*                   registered = DmDeviceFindLocked(entry->DeviceId);
    struct DmConsumerRequestRules rules;
    struct DmDmaLease*            lease = NULL;
    enum DeviceStage              activation = DevicePrepare;

    g_gateBus = bus;
    g_gateDevice = g_leaseDevice = entry;
    g_leaseOperations = g_platformDeviceOperations;
    registered->Bus.Operations = &g_leaseOperations;
    CHECK(registered->DmaLeases == 0 && registered->ActiveRequests == 0);

    // A refused preparation gives the lease back, and the stop then passes.
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(registered->DmaLeases == 0 && registered->ActiveRequests == 0);
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    __LeaseStop();
    CHECK(g_leaseStopStatus == OS_EOK && !DmConsumerIsPrepared(&entry->Consumer));

    // The dependency layer holds no lock when it asks whether the device is in
    // use, and it releases nothing when the answer is yes.
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    PlatformRequestRules(entry, &rules);
    rules.Stage.InUse = __LeaseInUse;
    registered->DmaLeases = 1;
    __GateStartOther();
    CHECK(DmConsumerSetStage(&entry->Consumer, 1, DeviceStop, &rules.Stage) == OS_EBUSY);
    CHECK(g_leaseIdleChecks == 1 && DmConsumerIsPrepared(&entry->Consumer));
    registered->DmaLeases = 0;
    CHECK(DmConsumerSetStage(&entry->Consumer, 1, DeviceStop, &rules.Stage) == OS_EOK);
    CHECK(g_leaseIdleChecks == 2 && entry->Consumer.Preparation == NULL);
    __GateEndOther();

    // The stop runs after the bus has granted DMA and before the registry
    // continues. It is refused, and the device stays prepared for the driver
    // that now holds the lease. The stop passes once the lease is released.
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &activation, sizeof(activation)) == OS_EOK);
    g_leaseOperations.PrepareDma = __LeaseGrantThenStop;
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EOK && lease != NULL);
    CHECK(g_leaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&entry->Consumer));
    CHECK(registered->DmaLeases == 1 && registered->ActiveRequests == 0);
    __LeaseStop();
    CHECK(g_leaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&entry->Consumer));
    DmDmaLeaseRelease(&lease);

    // The stop runs just before the bus is asked. It is refused too, and the
    // driver gets its lease.
    g_leaseOperations.PrepareDma = __LeaseStopThenGrant;
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EOK && lease != NULL);
    CHECK(g_leaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&entry->Consumer));
    DmDmaLeaseRelease(&lease);

    // Both are refused when the stop marks the device busy in between. Nothing
    // is released, no count stays raised, and the same stop then passes.
    g_leaseOperations.PrepareDma = __LeaseRefusedDuringStop;
    CHECK(DmDevicePrepareDmaForPrincipal(entry->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(g_leaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&entry->Consumer));
    CHECK(registered->DmaLeases == 0 && registered->ActiveRequests == 0);
    __LeaseStop();
    CHECK(g_leaseStopStatus == OS_EOK && entry->Consumer.Preparation == NULL);
    registered->Bus.Operations = &g_platformDeviceOperations;
}
