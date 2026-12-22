/** Model independent startup owners with outcomes that cannot be inferred from errno. */
struct __TestStartupOwner {
    struct DmStartupResult Result;
    unsigned int           Attempts;
};

static void
__TestStartupPrepare(
    _In_  void*                   context,
    _Out_ struct DmStartupResult* result)
{
    struct __TestStartupOwner* owner = context;

    // The handler runs with the DMA lock and then the PCI critical section held,
    // and nothing else (PrepareHardware in function-handlers.h).
    CHECK(g_lockDepth == 2 && g_lockStack[0] == &g_testDmaLock && g_lockStack[1] == &g_pciDevicesLock);
    owner->Attempts++;
    *result = owner->Result;
}

static const struct PciFunctionHandler g_startupOutcomeHandler = {
    .PrepareHardware = __TestStartupPrepare
};

static void
__StartupOutcomes(void)
{
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 64, .BusEnd = 1 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    struct __TestStartupOwner failed = {
        .Result = { .Status = OS_EUNKNOWN, .Outcome = DmStartupFailed }
    };
    struct __TestStartupOwner pending = {
        .Result = { .Status = OS_ENOTSUPPORTED, .Outcome = DmStartupRetry }
    };
    struct DmStartupResult result;
    PciHost_t* first;
    PciHost_t* second;
    PciDevice_t* firstEndpoint;
    PciDevice_t* secondEndpoint;
    uuid_t firstId;
    uuid_t secondId;
    unsigned int bindings = g_bindingCount;
    unsigned int drivers = g_driverRegistrations;
    unsigned int publications = g_publicationCount;
    unsigned int attempts;

    CHECK(PciEcamHostCreate(&configuration, &first) == OS_EOK);
    CHECK(PciHostRegister(first) == OS_EOK);
    configuration.Identification.Segment++;
    CHECK(PciEcamHostCreate(&configuration, &second) == OS_EOK);
    CHECK(PciHostRegister(second) == OS_EOK);
    firstEndpoint = __PublicationFunction(first->RootDevice, 0);
    secondEndpoint = __PublicationFunction(second->RootDevice, 0);
    first->RootDevice->Handler = &g_startupOutcomeHandler;
    first->RootDevice->Attachment = &failed;
    second->RootDevice->Handler = &g_startupOutcomeHandler;
    second->RootDevice->Attachment = &pending;

    PciRecoverAndRepublish(&result);
    CHECK(result.Outcome == DmStartupRetry && result.Status == OS_EUNKNOWN);
    CHECK(failed.Attempts == 1 && pending.Attempts == 1);
    CHECK(first->Status.State == PciHostFailed && first->Status.Error == OS_EUNKNOWN);
    CHECK(second->Status.State == PciHostReady);
    CHECK(g_bindingCount == bindings);
    firstId = firstEndpoint->DeviceId;
    secondId = secondEndpoint->DeviceId;
    CHECK(firstId != UUID_INVALID && secondId != UUID_INVALID);

    // A terminal owner stays blocked while another host completes with the same IDs.
    __DmStartupFromStatus(OS_EOK, &pending.Result);
    PciRecoverAndRepublish(&result);
    CHECK(result.Outcome == DmStartupFailed && result.Status == OS_EUNKNOWN);
    CHECK(failed.Attempts == 1 && pending.Attempts == 2);
    CHECK(g_bindingCount == bindings + 1);
    CHECK(firstEndpoint->DeviceId == firstId && secondEndpoint->DeviceId == secondId);
    PciRecoverAndRepublish(&result);
    CHECK(result.Outcome == DmStartupFailed);
    CHECK(failed.Attempts == 1 && g_bindingCount == bindings + 1);

    // Explicit removal completes the old lifecycle before a new attempt is allowed.
    CHECK(PciUnpublishDevice(first->RootDevice) == OS_EOK);
    CHECK(first->Status.State == PciHostReady && first->Status.Error == OS_EOK);
    __DmStartupFromStatus(OS_EOK, &failed.Result);
    PciRecoverAndRepublish(&result);
    CHECK(result.Outcome == DmStartupComplete);
    CHECK(failed.Attempts == 2 && g_bindingCount == bindings + 2);

    // Unknown configuration blocks startup, and unpublishing does not clear it.
    __PciHostSetState(second, PciHostConfigurationUnknown, OS_ENOTSUPPORTED);
    attempts = pending.Attempts;
    PciRecoverAndRepublish(&result);
    CHECK(result.Outcome == DmStartupFailed && result.Status == OS_ENOTSUPPORTED);
    CHECK(PciUnpublishDevice(second->RootDevice) == OS_EOK);
    CHECK(second->Status.State == PciHostConfigurationUnknown);
    PciRecoverAndRepublish(&result);
    CHECK(result.Outcome == DmStartupFailed && result.Status == OS_ENOTSUPPORTED);
    CHECK(pending.Attempts == attempts);

    first->RootDevice->Attachment = NULL;
    second->RootDevice->Attachment = NULL;
    CHECK(PciHostDestroy(first) == OS_EOK);
    CHECK(PciHostDestroy(second) == OS_EOK);
    CHECK(g_publicationCount == publications);
    g_driverRegistrations = drivers;
    puts("Startup outcomes: terminal host isolation, explicit retries, stable IDs and unchanged binding barrier passed");
}

/**
 * The locks around the preparation of shared hardware (__PciPrepareHardware).
 * The DMA lock comes before the PCI critical section, as in the requests that
 * turn DMA on. The fake locks in pci_host_test.c check the order on every call.
 */
static void
__PreparationLockOrder(void)
{
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 72, .BusEnd = 1 },
        .Base = 0xb0000000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    struct __TestStartupOwner owner = {
        .Result = { .Status = OS_EOK, .Outcome = DmStartupComplete }
    };
    struct PciFunctionHandler withoutPreparation = { 0 };
    struct DmStartupResult    result;
    PciHost_t*                host;
    PciDevice_t*              function;
    unsigned int              bindings = g_bindingCount;
    unsigned int              drivers = g_driverRegistrations;
    unsigned int              publications = g_publicationCount;
    unsigned int              starts = g_dmaHostStarts;
    unsigned int              ended = g_dmaHostStartsEnded;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(PciHostRegister(host) == OS_EOK);
    function = __PublicationFunction(host->RootDevice, 0);
    __PublicationFunction(host->RootDevice, 0);

    // Neither a function without a handler nor a handler without
    // PrepareHardware asks the DMA service for anything.
    function->Handler = &withoutPreparation;
    function->Attachment = &owner;
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupComplete && g_dmaHostStarts == starts);
    CHECK(PciUnpublishDevice(host->RootDevice) == OS_EOK);
    bindings = g_bindingCount;

    // A refused start does not call the handler. Startup gets the status of the
    // refusal: OS_ECANCELLED is tried again, OS_ENOENT is final.
    function->Handler = &g_startupOutcomeHandler;
    g_refuseDmaHostStart = OS_ECANCELLED;
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupRetry && result.Status == OS_ECANCELLED);
    CHECK(owner.Attempts == 0 && g_bindingCount == bindings);
    CHECK(g_dmaHostStarts == starts + 1 && g_dmaHostStartsEnded == ended && g_lockDepth == 0);
    g_refuseDmaHostStart = OS_ENOENT;
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupFailed && result.Status == OS_ENOENT);
    CHECK(owner.Attempts == 0 && g_dmaHostStartsEnded == ended && g_lockDepth == 0);
    g_refuseDmaHostStart = OS_EOK;

    // A start that the handler could not finish is ended too, so the DMA lock
    // and the critical section are free for the retry.
    __DmStartupRetryResult(OS_EBUSY, &owner.Result);
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupRetry && owner.Attempts == 1 && g_bindingCount == bindings);
    CHECK(g_dmaHostStarts == starts + 3 && g_dmaHostStartsEnded == ended + 1 && g_lockDepth == 0);
    owner.Result = (struct DmStartupResult) { .Status = OS_EUNKNOWN, .Outcome = DmStartupFailed };
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupFailed && owner.Attempts == 2);
    CHECK(g_dmaHostStartsEnded == ended + 2 && g_lockDepth == 0);

    // The start is asked for the function with the attachment, which is the DMA
    // host of the devices behind it, and not for the root of the PCI host.
    __DmStartupFromStatus(OS_EOK, &owner.Result);
    g_lastDmaHostStart = UUID_INVALID;
    PciPublishDevice(host->RootDevice, &result);
    CHECK(result.Outcome == DmStartupComplete && owner.Attempts == 3 && g_bindingCount > bindings);
    CHECK(g_dmaHostStarts == starts + 5 && g_dmaHostStartsEnded == ended + 3 && g_lockDepth == 0);
    CHECK(g_lastDmaHostStart == function->DeviceId && function->DeviceId != host->RootDevice->DeviceId);

    function->Attachment = NULL;
    CHECK(PciHostDestroy(host) == OS_EOK);
    CHECK(g_publicationCount == publications);
    g_driverRegistrations = drivers;
    puts("PCI preparation locks: DMA lock before the PCI section, refused and failed starts release both");
}
