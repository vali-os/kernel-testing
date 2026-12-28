static int g_busyPublicationPreparation;

static oserr_t
__PreparePublicationRetry(
    _In_ void* attachment)
{
    CHECK(attachment != NULL);
    return g_busyPublicationPreparation ? OS_EBUSY : OS_EOK;
}

static const struct PciFunctionHandler g_retryHandler = {
    .PrepareRemoval = __PreparePublicationRetry
};

static void
__PublicationHardwareRetry(void)
{
    struct DmStartupResult result;
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 46, .BusEnd = 2 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    PciHost_t*       host;
    PciDevice_t*     endpoint;
    PciDevice_t*     sibling;
    struct Rp1Bus*   bus;
    struct Rp1Child* child;
    uuid_t          childId;
    uuid_t          siblingId;
    unsigned int    publications = g_publicationCount;
    unsigned int    bindings = g_bindingCount;
    unsigned int    drivers = g_driverRegistrations;
    unsigned int    preparations = g_rp1RuntimeStarts;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    endpoint = __PublicationFunction(host->RootDevice, 0);
    sibling = __PublicationFunction(host->RootDevice, 0);
    bus = calloc(1, sizeof(*bus));
    child = calloc(1, sizeof(*child));
    CHECK(bus != NULL && child != NULL);
    bus->Parent = endpoint;
    bus->Children = child;
    bus->ChildCount = 1;
    atomic_init(&bus->HostBusReferences, 0);
    child->Bus = bus;
    child->Firmware.Name = "peripheral";
    child->Firmware.Compatible = "test,peripheral";
    child->Firmware.CompatibleLength = sizeof("test,peripheral");
    endpoint->Handler = &g_rp1PciHandler;
    endpoint->Attachment = bus;

    // A failed RP1 runtime must leave both its children and unrelated PCI
    // descriptions visible, without enabling any drivers in the host group.
    g_failRp1Runtime = OS_EBUSY;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(DmPublicationIsFinished(&host->Publication.Group));
    CHECK(g_publicationCount == publications + 4 && g_bindingCount == bindings);
    CHECK(g_rp1RuntimeStarts == preparations + 1);
    CHECK(bus->State == Rp1BusStopped && bus->Runtime == NULL);
    childId = child->DeviceId;
    siblingId = sibling->DeviceId;
    CHECK(childId != UUID_INVALID && siblingId != UUID_INVALID);
    CHECK(g_published[childId]->ParentId == endpoint->DeviceId);
    CHECK(g_published[siblingId]->ParentId == host->RootDevice->DeviceId);

    // Poison new registration to prove retries use the retained descriptions.
    g_failPublication = 1;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(child->DeviceId == childId && sibling->DeviceId == siblingId);
    CHECK(g_publicationCount == publications + 4 && g_bindingCount == bindings);
    CHECK(g_rp1RuntimeStarts == preparations + 2);
    g_failRp1Runtime = 0;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(Rp1BusIsSetUp(bus) && g_rp1RuntimeStarts == preparations + 3);
    CHECK(child->DeviceId == childId && sibling->DeviceId == siblingId);
    CHECK(g_publicationCount == publications + 4 && g_bindingCount == bindings + 2);
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_publicationCount == publications + 4 && g_bindingCount == bindings + 2);
    CHECK(g_failPublication == 1);
    g_failPublication = 0;
    CHECK(PciHostDestroy(host) == OS_EOK);
    CHECK(g_publicationCount == publications);
    g_driverRegistrations = drivers;
    puts("PCI preparation: RP1 failure retains unrelated descriptions, blocks binding and retries with stable IDs");
}

static void
__PublicationRetry(void)
{
    struct DmStartupResult result;
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 45, .BusEnd = 2 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    PciHost_t*   host;
    PciDevice_t* first;
    PciDevice_t* second;
    uuid_t       firstId;
    unsigned int publications = g_publicationCount;
    unsigned int bindings = g_bindingCount;
    unsigned int drivers = g_driverRegistrations;
    unsigned int writes;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    first = __PublicationFunction(host->RootDevice, 0);
    second = __PublicationFunction(host->RootDevice, 0);
    host->RootDevice->Handler = &g_retryHandler;
    host->RootDevice->Attachment = host;
    writes = g_bcmWrites + g_bridgeWrites;

    // Preparation fails before the group removal helper is entered. Preserve
    // the rollback intent, IDs and providers across repeated reconciliation.
    g_busyPublicationPreparation = 1;
    g_failPublication = 3;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(host->Publication.Cleanup == PciPublicationCleanupPending);
    CHECK(host->Publication.Group.State == DmPublicationCollecting);
    CHECK(g_publicationCount == publications + 2 && g_bindingCount == bindings);
    firstId = first->DeviceId;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(host->Publication.Cleanup == PciPublicationCleanupPending);
    CHECK(first->DeviceId == firstId && g_publicationCount == publications + 2);

    // Registry removal can also remain busy after preparation succeeds.
    g_busyPublicationPreparation = 0;
    g_failRemoval = 1;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(host->Publication.Cleanup == PciPublicationCleanupPending);
    CHECK(host->Publication.Group.State == DmPublicationRemoving);
    CHECK(first->DeviceId == firstId && g_bindingCount == bindings);
    g_failRemoval = 0;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(host->Publication.Cleanup == PciPublicationClean);
    CHECK(first->DeviceId != firstId && second->DeviceId != UUID_INVALID);
    CHECK(g_publicationCount == publications + 3);
    CHECK(g_bindingCount == bindings + 2);

    // A direct removal refused before rollback starts keeps the live group usable.
    firstId = first->DeviceId;
    g_busyPublicationPreparation = 1;
    CHECK(PciUnpublishDevice(host->RootDevice) == OS_EBUSY);
    CHECK(host->Publication.Cleanup == PciPublicationClean);
    CHECK(DmPublicationIsFinished(&host->Publication.Group));
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(first->DeviceId == firstId && g_bindingCount == bindings + 2);
    g_busyPublicationPreparation = 0;

    // A later binding failure keeps successful drivers and their IDs intact.
    CHECK(PciUnpublishDevice(host->RootDevice) == OS_EOK);
    g_failBinding = 2;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOOM);
    firstId = first->DeviceId;
    CHECK(g_bindingCount == bindings + 3);
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(first->DeviceId == firstId && g_bindingCount == bindings + 4);
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_publicationCount == publications + 3 && g_bindingCount == bindings + 4);
    CHECK(g_bcmWrites + g_bridgeWrites == writes);

    host->RootDevice->Attachment = NULL;
    CHECK(PciHostDestroy(host) == OS_EOK);
    CHECK(g_publicationCount == publications);
    g_driverRegistrations = drivers;
    puts("PCI reconciliation: unfinished rollback, partial binding and idempotent retries passed");
}

static void
__PublicationIoRetry(void)
{
    struct DmStartupResult result;
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 49, .BusEnd = 1 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    PciHost_t*   host;
    PciDevice_t* endpoint;
    unsigned int resources;
    unsigned int publications = g_publicationCount;
    unsigned int drivers = g_driverRegistrations;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    endpoint = __PublicationFunction(host->RootDevice, 0);
    endpoint->Resources.Bars[0] = (struct PciBar) {
        .State = PciBarAssigned, .Space = 2, .CpuAddress = 0xd0000000, .Size = 0x1000
    };
    endpoint->Resources.Bars[1] = endpoint->Resources.Bars[0];
    endpoint->Resources.Bars[1].CpuAddress += 0x1000;
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Status == OS_EOK);

    // A later cleanup failure preserves only the unfinished slots and host.
    g_failIoDestroyBase = 0xd0001000;
    CHECK(PciHostDestroy(host) == OS_EBUSY);
    CHECK(g_pciRoots.count == 1 && g_pciDevices.count == 1);
    CHECK(endpoint->DeviceId == UUID_INVALID && host->RootDevice->DeviceId == UUID_INVALID);
    CHECK(endpoint->PublishedIo[0].Type == DeviceIoInvalid);
    CHECK(endpoint->PublishedIo[1].Type == DeviceIoMemoryBased);
    CHECK(host->Publication.Cleanup == PciPublicationCleanupPending);
    CHECK(host->Publication.Group.State == DmPublicationCollecting);
    CHECK(host->Publication.Group.First == NULL && host->Publication.Group.Last == NULL);
    resources = g_resources;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(g_resources == resources && host->Publication.Cleanup == PciPublicationCleanupPending);
    g_failIoDestroyBase = 0;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(host->Publication.Cleanup == PciPublicationClean);
    CHECK(endpoint->DeviceId != UUID_INVALID && g_resources == resources + 2);
    CHECK(PciUnpublishDevice(host->RootDevice) == OS_EOK);

    // Registration can fail after BAR creation. Those handles have the same
    // persistent owner and must be cleaned before another publication attempt.
    g_failIoDestroyBase = 0xd0000000;
    g_failPublication = 2;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(host->Publication.Cleanup == PciPublicationCleanupPending);
    CHECK(host->Publication.Group.State == DmPublicationCollecting);
    CHECK(g_publicationCount == publications && endpoint->DeviceId == UUID_INVALID);
    CHECK(endpoint->PublishedIo[0].Type == DeviceIoMemoryBased);
    CHECK(endpoint->PublishedIo[1].Type == DeviceIoMemoryBased);
    resources = g_resources;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EBUSY);
    CHECK(g_resources == resources);
    g_failIoDestroyBase = 0;
    PciRecoverAndRepublish(&result);
    CHECK(result.Status == OS_EOK);
    CHECK(host->Publication.Cleanup == PciPublicationClean);
    CHECK(g_resources == resources + 2);
    CHECK(PciHostDestroy(host) == OS_EOK);
    CHECK(g_pciRoots.count == 0 && g_pciDevices.count == 0);
    CHECK(g_publicationCount == publications);
    g_driverRegistrations = drivers;
    puts("PCI I/O ownership: partial destruction, failed registration and publication retry passed");
}

// The state of a function when its ACPI node is looked up or removed: no lock is held, as
// the lookup waits for the AML thread, and the registry does not know the function. The
// lookup comes before the registration, and the removal after it has ended. The handles
// of the BARs are still there at the removal.
static void
__CheckNodePublication(enum __NodeCall call, PciDevice_t* device)
{
    CHECK(call == __NodeCallFind || call == __NodeCallRemove);
    CHECK(g_lockDepth == 0 && device->DeviceId == UUID_INVALID);
    if (call == __NodeCallRemove && device->Resources.Bars[0].Size != 0) {
        CHECK(device->PublishedIo[0].Type == DeviceIoMemoryBased);
    }
}

static void
__PublicationAcpiNodes(void)
{
    struct DmStartupResult result;
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 50, .BusEnd = 1 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    PciHost_t*   host;
    PciDevice_t* endpoint;
    unsigned int drivers = g_driverRegistrations;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    endpoint = __PublicationFunction(host->RootDevice, 0);
    endpoint->Resources.Bars[0] = (struct PciBar) {
        .State = PciBarAssigned, .Space = 2, .CpuAddress = 0xd0000000, .Size = 0x1000
    };
    memset(&g_nodeFake, 0, sizeof(g_nodeFake));
    g_nodeFake.Check = __CheckNodePublication;

    // The host root is no function and gets no lookup. A second pass finds the host
    // published and asks for nothing.
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Status == OS_EOK && endpoint->DeviceId != UUID_INVALID);
    CHECK(g_nodeFake.Calls[__NodeCallFind] == 1);
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Status == OS_EOK && g_nodeFake.Calls[__NodeCallFind] == 1);
    CHECK(g_nodeFake.Calls[__NodeCallRemove] == 0);

    // A controller record in use keeps the host and its handles. The retry goes on.
    g_nodeFake.Status[__NodeCallRemove] = OS_EBUSY;
    CHECK(PciHostDestroy(host) == OS_EBUSY);
    CHECK(g_nodeFake.Calls[__NodeCallRemove] == 1 && g_pciDevices.count == 1);
    CHECK(host->Publication.Cleanup == PciPublicationCleanupPending);
    CHECK(endpoint->PublishedIo[0].Type == DeviceIoMemoryBased);
    g_nodeFake.Status[__NodeCallRemove] = OS_EOK;
    CHECK(PciHostDestroy(host) == OS_EOK && g_pciDevices.count == 0);

    // The endpoint again, then the root.
    CHECK(g_nodeFake.Calls[__NodeCallRemove] == 3);
    memset(&g_nodeFake, 0, sizeof(g_nodeFake));
    g_driverRegistrations = drivers;
    puts("PCI ACPI nodes: lookup before registration and removal after it passed");
}

// The function when it is switched on: no lock is held, the registry does not know it, its
// ACPI node was looked up, and its BARs are registered.
static int g_powerStopsHost;

static void
__CheckPowerStep(PciDevice_t* device)
{
    CHECK(g_lockDepth == 0 && device->DeviceId == UUID_INVALID && !device->IsBridge);
    CHECK(g_nodeFake.Calls[__NodeCallFind] != 0);
    CHECK(device->PublishedIo[0].Type == DeviceIoMemoryBased);
    if (g_powerStopsHost) {
        __PciHostSetState(device->Host, PciHostConfigurationUnknown, OS_ENOTSUPPORTED);
    }
}

// Publishes a host with a bridge and one endpoint, and returns the result. The host is
// destroyed again.
static oserr_t
__PublishPoweredHost(int* isBound)
{
    struct DmStartupResult result;
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 52, .BusEnd = 1 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    PciHost_t*   host;
    PciDevice_t* endpoint;
    unsigned int registrations = g_driverRegistrations;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    (void)__PublicationFunction(host->RootDevice, 1);
    endpoint = __PublicationFunction(host->RootDevice, 0);
    endpoint->Header->VendorId = 0x8086;
    endpoint->Header->DeviceId = 0xa369;
    endpoint->Header->Class = 0x0C;
    endpoint->Header->Subclass = 0x80;
    endpoint->Header->Interface = 0x02;
    endpoint->Resources.Bars[0] = (struct PciBar) {
        .State = PciBarAssigned, .Space = 2, .CpuAddress = 0xd0000000, .Size = 0x1000
    };
    memset(&g_nodeFake, 0, sizeof(g_nodeFake));
    g_powerFake.Check = __CheckPowerStep;

    PciPublishDevice(host->RootDevice, &result);
    *isBound = (int)(g_driverRegistrations - registrations);
    CHECK((endpoint->DeviceId != UUID_INVALID) == (result.Status == OS_EOK));
    if (result.Status != OS_EOK) {
        CHECK(endpoint->PublishedIo[0].Type == DeviceIoInvalid);
    }
    CHECK(PciHostDestroy(host) == OS_EOK);
    g_driverRegistrations = registrations;
    return result.Status;
}

// A function is switched on before a driver can be told about it, once, and only when a
// driver takes it. One that can't be switched on is published without a driver. When its
// registers can't be put back, the whole host stops.
static void
__PublicationPowerStep(void)
{
    int isBound;

    memset(&g_powerFake, 0, sizeof(g_powerFake));
    CHECK(__PublishPoweredHost(&isBound) == OS_EOK && isBound == 1);
    CHECK(g_powerFake.Calls == 1 && g_powerFake.Searches == 1);
    CHECK(g_powerFake.Identification.Kind == DriverIdentityBus);
    CHECK(g_powerFake.Identification.VendorId == 0x8086 && g_powerFake.Identification.ProductId == 0xa369);
    CHECK(g_powerFake.Identification.Class == 0x000C0080 && g_powerFake.Identification.Subclass == 0x00020000);

    memset(&g_powerFake, 0, sizeof(g_powerFake));
    g_powerFake.NoDriver = 1;
    CHECK(__PublishPoweredHost(&isBound) == OS_EOK && isBound == 1);
    CHECK(g_powerFake.Calls == 0 && g_powerFake.Searches == 1);

    memset(&g_powerFake, 0, sizeof(g_powerFake));
    g_powerFake.Status = OS_EDEVFAULT;
    CHECK(__PublishPoweredHost(&isBound) == OS_EOK && isBound == 0 && g_powerFake.Calls == 1);

    g_powerStopsHost = 1;
    CHECK(__PublishPoweredHost(&isBound) == OS_ENOTSUPPORTED && isBound == 0);
    g_powerStopsHost = 0;
    memset(&g_powerFake, 0, sizeof(g_powerFake));
    memset(&g_nodeFake, 0, sizeof(g_nodeFake));
    puts("PCI power step: before the registration, for functions with a driver, and its failures passed");
}
