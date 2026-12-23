// Uses the real registry, publication group and RP1 provider callbacks. Firmware
// decoding is tested separately; these small inventories isolate ownership.
static const struct PciDevice* g_dmaParent;
static uint32_t g_dmaNode;
static uuid_t g_dmaHostId = 123;
static enum DmDmaCachePolicy g_dmaCachePolicy = DmDmaCacheNonCoherent;

oserr_t
Rp1GetDmaDescription(
    _In_  const struct PciDevice*   parent,
    _In_  uint32_t                  node,
    _Out_ struct PciDmaDescription* description)
{
    // Validate routing through the actual provider while the PCI fixture tests
    // the real configured query. An unexpected query fails this ownership test.
    CHECK(g_dmaParent != NULL && parent == g_dmaParent && node == g_dmaNode);
    CHECK(g_registryLocks == 0 && parent->HostBusReferences != 0);
    memset(description, 0, sizeof(*description));
    description->Host.HostId = g_dmaHostId;
    description->CachePolicy = g_dmaCachePolicy;
    description->Map.Count = 1;
    description->Map.Ranges[0].Length = 0x2000;
    return OS_EOK;
}

int
PciFunctionHasUnplacedBar(
    _In_ const struct PciBar bars[PCI_BAR_COUNT],
    _In_ int                 io)
{
    // Every BAR of this fixture has an address. pci-publish-test.sh covers a
    // function with a BAR that has none.
    (void)bars; (void)io;
    return 0;
}

oserr_t
FdtComposeRp1Dma(
    _In_  const struct FdtPciHost* host,
    _In_  uint32_t                 childNode,
    _In_  const FdtDmaMap_t*       parent,
    _Out_ FdtDmaMap_t*             map)
{
    // Only the attachment of an RP1 function checks the children this way.
    (void)host; (void)childNode; (void)parent; (void)map;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

oserr_t
FdtEnumerateRp1Children(
    _In_ const struct FdtPciHost* host,
    _In_ const struct FdtRp1Range* apertures,
    _In_ uint32_t rangeCount,
    _In_ FdtRp1DeviceFn callback,
    _In_ void* context)
{
    // These registry tests supply inventory directly. Catch accidental discovery
    // rather than making this stub appear to validate any firmware.
    (void)host; (void)apertures; (void)rangeCount; (void)callback; (void)context;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

const struct PciHostIdentification*
PciHostGetIdentification(
    _In_ const PciHost_t* host)
{
    // Match the host accessor for PCI DMA queries in the shared registry fixture.
    return host == NULL ? NULL : &host->Identification;
}

// bus/pci/host.c is not part of this fixture. These two match its accessors.
uuid_t
PciHostGetRootDeviceId(
    _In_ const PciHost_t* host)
{
    return host->RootDevice == NULL ? UUID_INVALID : host->RootDevice->DeviceId;
}

uuid_t
PciHostGetInterruptControllerId(
    _In_ const PciHost_t* host)
{
    return host->InterruptControllerId;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    // These ownership operations require no discovery or hardware diagnostics.
    (void)level; (void)format;
    CHECK(0);
}

static struct Rp1Bus*
__ProviderInventory(
    _In_ PciDevice_t* parent)
{
    static PciHost_t host = { .InterruptControllerId = 1234 };
    struct Rp1Bus* bus = calloc(1, sizeof(*bus));
    struct Rp1Child* first = calloc(1, sizeof(*first));
    struct Rp1Child* second = calloc(1, sizeof(*second));

    // Two children expose mistakes where releasing one child releases the bus.
    CHECK(bus != NULL && first != NULL && second != NULL);
    usched_mtx_init(&bus->Lock, USCHED_MUTEX_PLAIN);
    bus->Parent = parent;
    parent->Host = &host;
    atomic_init(&bus->HostBusReferences, 0);
    bus->Children = first;
    bus->ChildCount = 2;
    first->Bus = bus;
    first->Firmware.Name = "usb@200000";
    first->Firmware.NodeOffset = 100;
    first->Firmware.Compatible = "test,specific-usb\0snps,dwc3";
    first->Firmware.CompatibleLength = sizeof("test,specific-usb\0snps,dwc3");
    first->Firmware.RegisterCount = 1;
    first->Firmware.Registers[0].Base = 0x1f00200000ULL;
    first->Firmware.Registers[0].Length = 0x10000;
    *second = *first;
    second->Firmware.Name = "usb@300000";
    second->Firmware.NodeOffset = 200;
    second->Firmware.Registers[0].Base = 0x1f00300000ULL;
    first->Next = second;
    return bus;
}

static void
__ProviderParent(
    _InOut_ struct DmPublicationGroup* group,
    _InOut_ PciDevice_t* parent)
{
    struct DmDeviceRegistration registration = {
        .Description = __NewDescription(),
        .Kind = DmDeviceDescriptionGeneric,
        .Bus = { .Operations = &g_pciDeviceBusOperations, .Context = parent }
    };

    // The parent registry reference and its child references share one PCI count.
    CHECK(DmPublicationAdd(group, &registration, 0, &parent->DeviceId) == OS_EOK);
    CHECK(parent->HostBusReferences == 1);
}

static void
__TestRp1Providers(void)
{
    struct DmPublicationGroup group = { 0 };
    struct DmPublicationGroup otherGroup = { 0 };
    PciDevice_t parent = { 0 };
    PciDevice_t otherParent = { 0 };
    struct Rp1Bus* bus = __ProviderInventory(&parent);
    struct Rp1Bus* other = __ProviderInventory(&otherParent);
    struct Rp1Child* first = bus->Children;
    struct Rp1Child* second = first->Next;
    DmDevice_t* request;
    struct DmDeviceBus kept;
    struct OSIOCtlBusControl control = { 0 };
    struct DeviceInterruptSourceQuery support;
    struct DeviceInterruptSourceRequest interrupt = { 0 };
    PlatformDevice_t* published;
    size_t value = 0;
    unsigned int forgotten;
    unsigned int lockEntries;

    __ProviderParent(&group, &parent);
    __ProviderParent(&otherGroup, &otherParent);
    CHECK(Rp1BusPublish(bus, &otherParent, &group) == OS_EINVALPARAMS);
    CHECK(parent.HostBusReferences == 1 && otherParent.HostBusReferences == 1);

    // A standalone firmware inventory must not supply a provider. Restoring its
    // parent afterward is test setup only; attached buses never change parents.
    bus->Parent = NULL;
    CHECK(__Rp1BusAddReference(first) == OS_ENOTSUPPORTED);
    CHECK(atomic_load(&bus->HostBusReferences) == 0);
    bus->Parent = &parent;

    // Overflow must fail before RP1 increments its own count. A wrapped PCI
    // count could otherwise let host destruction proceed with live children.
    parent.HostBusReferences = UINT_MAX;
    CHECK(__Rp1BusAddReference(first) == OS_EOVERFLOW);
    CHECK(parent.HostBusReferences == UINT_MAX && atomic_load(&bus->HostBusReferences) == 0);
    parent.HostBusReferences = 1;

    g_failPublicationAllocation = 1;
    CHECK(Rp1BusPublish(bus, &parent, &group) == OS_EOOM);
    g_failPublicationAllocation = 0;
    g_failAllocation = 1;
    CHECK(Rp1BusPublish(bus, &parent, &group) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(parent.HostBusReferences == 1 && atomic_load(&bus->HostBusReferences) == 0);

    // Invalid parent registration fails after AddReference. The real registry must
    // balance that keep, including when an earlier child is already published.
    CHECK(__Rp1PublishChild(&group, UINT_MAX, first) == OS_ENOENT);
    CHECK(parent.HostBusReferences == 1 && first->DeviceId == UUID_INVALID);
    CHECK(__Rp1PublishChild(&group, parent.DeviceId, first) == OS_EOK);
    CHECK(__Rp1PublishChild(&group, UINT_MAX, second) == OS_ENOENT);
    CHECK(parent.HostBusReferences == 2 && atomic_load(&bus->HostBusReferences) == 1);
    CHECK(second->DeviceId == UUID_INVALID);
    CHECK(Rp1BusDestroy(bus) == OS_EBUSY);
    CHECK(DmPublicationRemove(&group) == OS_EOK);
    CHECK(parent.HostBusReferences == 0 && atomic_load(&bus->HostBusReferences) == 0);
    CHECK(first->DeviceId == UUID_INVALID);
    CHECK(group.State == DmPublicationCollecting);
    __ProviderParent(&group, &parent);

    CHECK(Rp1BusPublish(bus, &parent, &group) == OS_EOK);
    CHECK(Rp1BusPublish(other, &otherParent, &otherGroup) == OS_EOK);
    CHECK(bus->State == Rp1BusStopped && bus->Runtime == NULL);
    CHECK(other->State == Rp1BusStopped && other->Runtime == NULL);
    CHECK(parent.HostBusReferences == 3 && otherParent.HostBusReferences == 3);
    CHECK(atomic_load(&bus->HostBusReferences) == 2);
    CHECK(DmDeviceFindLocked(first->DeviceId)->Bus.Context == first);
    CHECK(((PlatformDevice_t*)DmDeviceFindLocked(first->DeviceId)->Device)->Pending == 0);
    published = (PlatformDevice_t*)DmDeviceFindLocked(first->DeviceId)->Device;
    CHECK(published->CompatibleLength == first->Firmware.CompatibleLength);
    CHECK(!memcmp(published->Compatibles, first->Firmware.Compatible, published->CompatibleLength));
    CHECK(published->Registers[0].Length == first->Firmware.Registers[0].Length);
    CHECK(!DmDeviceIsBindable(first->DeviceId));
    bus->State = Rp1BusStopped;
    memset(&support, 0, sizeof(support));
    lockEntries = g_rp1LockEntries;
    __AssignDriver(first->DeviceId, 700);
    CHECK(DmHandleIoctl(700, first->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &support, sizeof(support)) == OS_EBUSY);
    CHECK(g_rp1LockEntries == lockEntries + 1 && g_rp1LockDepth == 0);
    CHECK(support.ControllerID == UUID_INVALID && support.Kind == InterruptSourceInvalid);
    bus->State = Rp1BusRunning;
    first->Firmware.InterruptCount = 2;
    __AssignDriver(first->DeviceId, 700);
    CHECK(DmHandleIoctl(700, first->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &support, sizeof(support)) == OS_EOK);
    CHECK(support.ControllerID == 1234 && support.Index == 0);
    CHECK(support.Kind == InterruptSourceMessage);

    // A request on a different attachment needs neither this attachment's lock
    // nor the global PCI lock. Call directly because registry entry is forbidden
    // while holding an attachment lock.
    usched_mtx_lock(&other->Lock);
    memset(&support, 0, sizeof(support));
    lockEntries = g_rp1LockEntries;
    CHECK(__Rp1BusControl(first, 700, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &support, sizeof(support)) == OS_EOK);
    // Three short sections under the bus lock: the request gate marks the
    // child busy, the query reads the runtime, and the gate marks it idle.
    CHECK(g_rp1LockEntries == lockEntries + 3 && g_rp1LockDepth == 1);
    CHECK(__Rp1BusControl(first, 700, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &interrupt, sizeof(interrupt)) == OS_ENOTSUPPORTED);
    CHECK(g_pciLocks == 0 && g_rp1LockDepth == 1);
    usched_mtx_unlock(&other->Lock);
    first->Firmware.InterruptCount = 0;
    __AssignDriver(first->DeviceId, 700);
    CHECK(DmHandleIoctl(700, first->DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
        &control, sizeof(control)) == OS_ENOTSUPPORTED);
    CHECK(DmHandleIoctl2(700, first->DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        0, 0, 4, &value) == OS_ENOTSUPPORTED);

    // Hold a real registry request while removal is attempted. Child entries,
    // parent references and the group must survive until that request finishes.
    CHECK(DmDeviceRequestAcquire(second->DeviceId, &request) == OS_EOK);
    forgotten = g_forgotten;
    CHECK(DmPublicationRemove(&group) == OS_EBUSY);
    CHECK(g_forgotten == forgotten && parent.HostBusReferences == 3);
    CHECK(second->DeviceId != UUID_INVALID && parent.DeviceId != UUID_INVALID);
    CHECK(Rp1BusDestroy(bus) == OS_EBUSY);
    DmDeviceRequestRelease(request);

    // A separate provider owner survives registry removal. Release must leave
    // the child allocated so the group can clear its saved ID after the callback.
    kept = DmDeviceFindLocked(first->DeviceId)->Bus;
    CHECK(kept.Operations->AddReference(kept.Context) == OS_EOK);
    CHECK(DmPublicationRemove(&group) == OS_EOK);
    CHECK(first->DeviceId == UUID_INVALID && second->DeviceId == UUID_INVALID);
    CHECK(parent.HostBusReferences == 1 && atomic_load(&bus->HostBusReferences) == 1);
    CHECK(Rp1BusDestroy(bus) == OS_EBUSY);
    CHECK(otherParent.HostBusReferences == 3 && atomic_load(&other->HostBusReferences) == 2);
    kept.Operations->Release(kept.Context);
    CHECK(parent.HostBusReferences == 0 && atomic_load(&bus->HostBusReferences) == 0);
    CHECK(Rp1BusDestroy(bus) == OS_EOK);
    CHECK(DmPublicationRemove(&otherGroup) == OS_EOK);
    CHECK(otherParent.HostBusReferences == 0);
    CHECK(Rp1BusDestroy(other) == OS_EOK);
    CHECK(Rp1BusDestroy(NULL) == OS_EOK);
    puts("RP1 providers: exact contexts, failure rollback, active requests, kept children and independent parents passed");
}

static void
__TestRp1DmaLease(void)
{
    PciDevice_t root = { .DeviceId = 700 };
    PciHost_t host = { .RootDevice = &root };
    PciDevice_t parent = { .Host = &host };
    struct Rp1Bus* bus = __ProviderInventory(&parent);
    struct DmPublicationGroup group = { 0 };
    struct DmDmaLease* lease = NULL;
    struct Rp1Child* child = bus->Children;
    DmDmaDescription_t described;

    parent.Host = &host;

    // A surviving lease must also keep the saved child ID and PCI owner alive
    // when removal through the real publication group is retried later.
    __ProviderParent(&group, &parent);
    CHECK(Rp1BusPublish(bus, &parent, &group) == OS_EOK);
    __AssignDriver(child->DeviceId, 1);
    g_dmaParent = &parent;
    g_dmaNode = child->Firmware.NodeOffset;
    // Neither a description nor a refused preparation leaves a lease. An
    // anonymous host or unknown cache behavior must not produce one.
    g_dmaHostId = UUID_INVALID;
    CHECK(DmDevicePrepareDmaForPrincipal(child->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    g_dmaHostId = 123;
    g_dmaCachePolicy = DmDmaCacheUnknown;
    CHECK(DmDevicePrepareDmaForPrincipal(child->DeviceId, 1, &lease) == OS_ENOTSUPPORTED && lease == NULL);
    g_dmaCachePolicy = DmDmaCacheNonCoherent;
    CHECK(DmDevicePrepareDmaForPrincipal(child->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(DmDeviceDescribeDma(child->DeviceId, &described) == OS_EOK && !DmDeviceDmaInUse(child->DeviceId));
    bus->State = Rp1BusRunning;
    CHECK(DmDevicePrepareDmaForPrincipal(child->DeviceId, 1, &lease) == OS_EOK);
    CHECK(DmDeviceDmaInUse(child->DeviceId) && DmDeviceFindLocked(child->DeviceId)->DmaLeases == 1);
    CHECK(DmDmaLeaseGetDescription(lease)->DeviceId == child->DeviceId);
    // The children's DMA host is the RP1 function, so a stop of their group
    // reaches no other function of the PCI host.
    CHECK(DmDmaLeaseGetDescription(lease)->HostId == parent.DeviceId && parent.DeviceId != root.DeviceId);
    CHECK(((PlatformDevice_t*)DmDeviceFindLocked(child->DeviceId)->Device)->Pending == 0);
    CHECK(DmPublicationRemove(&group) == OS_EBUSY);
    CHECK(child->DeviceId != UUID_INVALID && parent.HostBusReferences != 0);
    CHECK(Rp1BusDestroy(bus) == OS_EBUSY);
    DmDmaLeaseRelease(&lease);
    CHECK(!DmDeviceDmaInUse(child->DeviceId) && DmDeviceFindLocked(child->DeviceId)->DmaLeases == 0);
    CHECK(DmPublicationRemove(&group) == OS_EOK);
    CHECK(parent.HostBusReferences == 0);
    CHECK(group.State == DmPublicationCollecting);
    CHECK(Rp1BusDestroy(bus) == OS_EOK);
    g_dmaParent = NULL;
}


// The operations of an RP1 child with a DMA preparation that lets a stop run at
// chosen points. The registry has counted the lease by then.
static struct DmDeviceBusOperations g_rp1LeaseOperations;
static struct Rp1Child*             g_rp1LeaseChild;
static oserr_t                      g_rp1LeaseStopStatus;

static void
__Rp1LeaseStop(void)
{
    enum DeviceStage stage = DeviceStop;

    g_rp1LeaseStopStatus = DmHandleIoctl(1, g_rp1LeaseChild->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage));
}

// The bus grants DMA, and the stop runs before the registry continues.
static oserr_t
__Rp1GrantThenStop(void* context, uuid_t principal, struct DmDmaDescription* description)
{
    oserr_t status = g_rp1ChildBusOperations.PrepareDma(context, principal, description);

    CHECK(status == OS_EOK && DmDeviceDmaInUse(g_rp1LeaseChild->DeviceId));
    __Rp1LeaseStop();
    return status;
}

// The stop has marked the child busy when the bus is asked. The bus refuses,
// and the stop finds the lease counted for this request.
static oserr_t
__Rp1RefusedDuringStop(void* context, uuid_t principal, struct DmDmaDescription* description)
{
    struct DmConsumerRequestRules rules;
    oserr_t                       status;

    CHECK(DmConsumerRequestBegin(&g_rp1LeaseChild->Consumer, &g_rp1LeaseChild->Bus->Lock,
        &g_rp1LeaseChild->Bus->Idle, __Rp1CheckBus, g_rp1LeaseChild) == OS_EOK);
    status = g_rp1ChildBusOperations.PrepareDma(context, principal, description);
    Rp1RequestRules(g_rp1LeaseChild, &rules);
    g_rp1LeaseStopStatus = rules.Stage.InUse(rules.Stage.Context) ? OS_EBUSY : OS_EOK;
    DmConsumerRequestEnd(&g_rp1LeaseChild->Consumer, &g_rp1LeaseChild->Bus->Lock, &g_rp1LeaseChild->Bus->Idle);
    return status;
}

// Marks the child as prepared by process 1. Its plan has one entry with an
// owner, whose token is not modelled, so the stop has nothing to call.
static void
__Rp1LeasePrepare(void)
{
    struct DmPreparation* preparation = calloc(1, sizeof(struct DmPreparation));

    CHECK(preparation != NULL);
    preparation->Principal = 1;
    preparation->State = DmPreparationComplete;
    g_rp1LeaseChild->Consumer.Preparation = preparation;
}

// A stop of an RP1 child against its DMA leases, with the real registry: the
// same cases as __NativeDmaLeaseStop has for the platform bus.
static void
__TestRp1DmaLeaseStop(void)
{
    PciDevice_t                  root = { .DeviceId = 700 };
    PciHost_t                    host = { .RootDevice = &root };
    PciDevice_t                  parent = { .Host = &host };
    struct Rp1Bus*               bus = __ProviderInventory(&parent);
    struct DmPublicationGroup    group = { 0 };
    struct FdtPlatformDependency plan = { .Kind = FdtPlatformClock };
    struct DmDmaLease*           lease = NULL;
    DmDevice_t*                  registered;

    parent.Host = &host;
    __ProviderParent(&group, &parent);
    CHECK(Rp1BusPublish(bus, &parent, &group) == OS_EOK);
    g_rp1LeaseChild = bus->Children;
    g_rp1LeaseChild->Consumer.Plan = &plan;
    g_rp1LeaseChild->Consumer.PlanCount = 1;
    __AssignDriver(g_rp1LeaseChild->DeviceId, 1);
    registered = DmDeviceFindLocked(g_rp1LeaseChild->DeviceId);
    g_rp1LeaseOperations = g_rp1ChildBusOperations;
    registered->Bus.Operations = &g_rp1LeaseOperations;
    g_dmaParent = &parent;
    g_dmaNode = g_rp1LeaseChild->Firmware.NodeOffset;
    g_dmaHostId = 123;
    g_dmaCachePolicy = DmDmaCacheNonCoherent;
    bus->State = Rp1BusRunning;

    // A refused preparation gives the lease back.
    CHECK(DmDevicePrepareDmaForPrincipal(g_rp1LeaseChild->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(registered->DmaLeases == 0 && registered->ActiveRequests == 0);
    __Rp1LeasePrepare();
    __Rp1LeaseStop();
    CHECK(g_rp1LeaseStopStatus == OS_EOK && g_rp1LeaseChild->Consumer.Preparation == NULL);

    // A stop after the grant is refused while the lease is held, and passes
    // once it is released.
    __Rp1LeasePrepare();
    g_rp1LeaseOperations.PrepareDma = __Rp1GrantThenStop;
    CHECK(DmDevicePrepareDmaForPrincipal(g_rp1LeaseChild->DeviceId, 1, &lease) == OS_EOK && lease != NULL);
    CHECK(g_rp1LeaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&g_rp1LeaseChild->Consumer));
    CHECK(registered->DmaLeases == 1 && registered->ActiveRequests == 0);
    __Rp1LeaseStop();
    CHECK(g_rp1LeaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&g_rp1LeaseChild->Consumer));
    DmDmaLeaseRelease(&lease);
    CHECK(registered->DmaLeases == 0);

    // Both are refused when the stop marks the child busy before the bus is
    // asked. No count stays raised, and the same stop then passes.
    g_rp1LeaseOperations.PrepareDma = __Rp1RefusedDuringStop;
    CHECK(DmDevicePrepareDmaForPrincipal(g_rp1LeaseChild->DeviceId, 1, &lease) == OS_EBUSY && lease == NULL);
    CHECK(g_rp1LeaseStopStatus == OS_EBUSY && DmConsumerIsPrepared(&g_rp1LeaseChild->Consumer));
    CHECK(registered->DmaLeases == 0 && registered->ActiveRequests == 0);
    __Rp1LeaseStop();
    CHECK(g_rp1LeaseStopStatus == OS_EOK && g_rp1LeaseChild->Consumer.Preparation == NULL);

    registered->Bus.Operations = &g_rp1ChildBusOperations;
    g_rp1LeaseChild->Consumer.Plan = NULL;
    g_rp1LeaseChild->Consumer.PlanCount = 0;
    CHECK(DmPublicationRemove(&group) == OS_EOK);
    CHECK(Rp1BusDestroy(bus) == OS_EOK);
    g_dmaParent = NULL;
    puts("RP1 DMA leases: a stop is refused from the count until the release, a refused preparation leaves none");
}
