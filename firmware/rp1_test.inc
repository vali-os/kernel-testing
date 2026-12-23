// Included by pci_host_test.c to share its firmware and PCI register fixtures.
static unsigned int g_rp1Children;

static void
__Rp1Count(const struct FdtRp1Device* device, void* context)
{
    (void)device;
    (void)context;
    g_rp1Children++;
}

static struct Rp1Child*
__Rp1Find(struct Rp1Bus* bus, const char* name)
{
    struct Rp1Child* child;

    for (child = bus->Children; child != NULL; child = child->Next) {
        if (!strcmp(child->Firmware.Name, name)) {
            return child;
        }
    }
    return NULL;
}

static uint8_t*
__Rp1Property(const struct FdtPciHost* host, uint32_t node, const char* name)
{
    uint8_t* base = (uint8_t*)__TreeFixtureFor(host->Tree)->Blob;
    uint8_t* strings = base + FdtReadBe32(base + 12);
    uint8_t* cursor = base + FdtReadBe32(base + 8) + node + 4;

    cursor += FDT_ALIGN(strlen((char*)cursor) + 1);
    while (FdtReadBe32(cursor) == FDT_PROP) {
        if (!strcmp((char*)strings + FdtReadBe32(cursor + 8), name)) {
            return cursor + 12;
        }
        cursor += 12 + FDT_ALIGN(FdtReadBe32(cursor + 4));
    }
    return NULL;
}

// Builds the bus after a change to the description of one child. Only that
// child is missing, and it has one error line.
static void
__Rp1LeftOut(
    _In_ const struct FdtPciHost* host,
    _In_ const struct PciBar*     bars,
    _In_ const char*              name,
    _In_ unsigned int             children)
{
    struct Rp1Bus* bus = NULL;

    g_diagnosticNeedle = " is left out, ";
    g_diagnosticMatches = 0;
    CHECK(__FixtureRp1Bus(host, bars, &bus) == OS_EOK);
    CHECK(g_diagnosticMatches == 1);
    g_diagnosticNeedle = NULL;
    CHECK(bus->ChildCount == children - 1);
    CHECK(__Rp1Find(bus, name) == NULL);
    CHECK(__Rp1Find(bus, "usb@200000") != NULL);
    CHECK(Rp1BusDestroy(bus) == OS_EOK);
}

static oserr_t
__Rp1FirmwareHostDma(
    _In_  PciHost_t*                host,
    _Out_ struct PciDmaDescription* description)
{
    return FdtPciDmaMap(host->Firmware, &description->Map);
}

// Attaches the RP1 function after a change to the firmware. The children named
// in missing are left out with one error line each, and all others are there.
static void
__Rp1AttachWithout(
    _In_ const struct FdtPciHost* firmware,
    _In_ const struct PciBar*     bars,
    _In_ unsigned int             children,
    _In_ const char* const*       missing,
    _In_ unsigned int             missingCount)
{
    const struct PciHostOperations operations = { .GetDmaDescription = __Rp1FirmwareHostDma };
    PciHost_t                      host = { .Operations = &operations, .Firmware = firmware };
    PciNativeHeader_t              header = { .VendorId = RP1_VENDOR_ID, .DeviceId = RP1_DEVICE_ID };
    PciDevice_t                    endpoint = { .Host = &host, .Header = &header, .Bus = 1 };
    struct Rp1Bus*                 bus;
    struct Rp1Child*               child;
    unsigned int                   listed = 0;

    CHECK(__RefreshFixture(firmware->Tree) == OS_EOK);
    endpoint.Handler = &g_rp1PciHandler;
    endpoint.Resources.Firmware = firmware;
    memcpy(endpoint.Resources.Bars, bars, sizeof(endpoint.Resources.Bars));

    g_diagnosticNeedle = " is left out, ";
    g_diagnosticMatches = 0;
    CHECK(endpoint.Handler->Attach(&endpoint, &endpoint.Resources, &endpoint.Attachment) == OS_EOK);
    CHECK(g_diagnosticMatches == missingCount);
    g_diagnosticNeedle = NULL;

    bus = endpoint.Attachment;
    CHECK(bus->ChildCount == children - missingCount);
    for (child = bus->Children; child != NULL; child = child->Next) {
        listed++;
    }
    CHECK(listed == bus->ChildCount);
    for (unsigned int i = 0; i < missingCount; i++) {
        CHECK(__Rp1Find(bus, missing[i]) == NULL);
    }
    CHECK(__Rp1Find(bus, "ethernet@100000") != NULL);
    CHECK(Rp1BusDestroy(bus) == OS_EOK);
}

// Gives a property of a node another name that the tree uses somewhere.
// Returns the old name, to put it back with __Rp1Word.
static uint8_t*
__Rp1Rename(
    _In_  const struct FdtPciHost* host,
    _In_  uint8_t*                 value,
    _In_  const char*              name,
    _Out_ uint32_t*                oldName)
{
    uint8_t* base = (uint8_t*)__TreeFixtureFor(host->Tree)->Blob;
    char*    strings = (char*)base + FdtReadBe32(base + 12);
    uint32_t length = FdtReadBe32(base + 32);
    uint8_t* nameOffset = value - 4;

    *oldName = FdtReadBe32(nameOffset);
    for (uint32_t offset = 0; offset < length; offset += (uint32_t)strlen(strings + offset) + 1) {
        if (!strcmp(strings + offset, name)) {
            __Word(nameOffset, offset);
            return nameOffset;
        }
    }
    CHECK(!"the tree does not use the name");
    return NULL;
}

// A child names a source the RP1 does not have. The firmware decoder refuses
// such a number, so the number is changed after the children were read.
static void
__Rp1SourceOutOfRange(
    _In_ const struct FdtPciHost* firmware,
    _In_ const struct PciBar*     bars,
    _In_ unsigned int             children)
{
    const struct PciHostOperations operations = { .GetDmaDescription = __Rp1FirmwareHostDma };
    PciHost_t                      host = { .Operations = &operations, .Firmware = firmware };
    PciNativeHeader_t              header = { .VendorId = RP1_VENDOR_ID, .DeviceId = RP1_DEVICE_ID };
    PciDevice_t                    endpoint = { .Host = &host, .Header = &header, .Bus = 1 };
    struct Rp1Bus*                 bus;

    endpoint.Handler = &g_rp1PciHandler;
    endpoint.Resources.Firmware = firmware;
    memcpy(endpoint.Resources.Bars, bars, sizeof(endpoint.Resources.Bars));
    CHECK(endpoint.Handler->Attach(&endpoint, &endpoint.Resources, &endpoint.Attachment) == OS_EOK);
    bus = endpoint.Attachment;
    CHECK(bus->ChildCount == children);

    __Rp1Find(bus, "usb@200000")->Firmware.Interrupts[0].Number = FDT_RP1_INTERRUPT_COUNT;
    __Rp1Find(bus, "usb@300000")->Firmware.Interrupts[0].Number = UINT32_MAX;
    g_diagnosticNeedle = "the RP1 has no interrupt source";
    g_diagnosticMatches = 0;
    __Rp1LeaveOutChildren(bus);
    CHECK(g_diagnosticMatches == 2);
    g_diagnosticNeedle = NULL;
    CHECK(__Rp1Find(bus, "usb@200000") == NULL && __Rp1Find(bus, "usb@300000") == NULL);
    CHECK(bus->ChildCount == children - 2 && __Rp1Find(bus, "ethernet@100000") != NULL);
    CHECK(Rp1BusDestroy(bus) == OS_EOK);
}

// The checks between the children, made when the function is attached.
static void
__Rp1LeaveOut(
    _In_ const struct FdtPciHost* host,
    _In_ const struct PciBar*     bars,
    _In_ const struct Rp1Bus*     inventory)
{
    const struct Rp1Child* usb0 = __Rp1Find((struct Rp1Bus*)inventory, "usb@200000");
    const struct Rp1Child* usb1 = __Rp1Find((struct Rp1Bus*)inventory, "usb@300000");
    const struct Rp1Child* gpio = __Rp1Find((struct Rp1Bus*)inventory, "gpio@d0000");
    const char* const      both[] = { "usb@200000", "usb@300000" };
    const char* const      one[] = { "gpio@d0000" };
    const char* const      noDma[] = { "usb@300000" };
    unsigned int           count = inventory->ChildCount;
    uint8_t*               property;
    uint32_t               saved;

    CHECK(usb0 != NULL && usb1 != NULL && gpio != NULL);
    __Rp1AttachWithout(host, bars, count, NULL, 0);

    // Two children on one interrupt source: neither is published.
    property = __Rp1Property(host, usb1->Firmware.NodeOffset, "interrupts");
    saved = FdtReadBe32(property);
    __Word(property, usb0->Firmware.Interrupts[0].Number);
    __Rp1AttachWithout(host, bars, count, both, 2);
    __Word(property, saved);

    // One child that names a source twice.
    property = __Rp1Property(host, gpio->Firmware.NodeOffset, "interrupts");
    saved = FdtReadBe32(property + 8);
    __Word(property + 8, FdtReadBe32(property));
    __Rp1AttachWithout(host, bars, count, one, 1);
    __Word(property + 8, saved);

    // A child behind an IOMMU has no direct DMA path. The other children keep
    // theirs. Its "status" is renamed, and a node without one is enabled.
    property = __Rp1Property(host, usb1->Firmware.NodeOffset, "status");
    property = __Rp1Rename(host, property, "iommus", &saved);
    __Rp1AttachWithout(host, bars, count, noDma, 1);
    __Word(property, saved);
    __Rp1AttachWithout(host, bars, count, NULL, 0);
    __Rp1SourceOutOfRange(host, bars, count);
}

#include "rp1_lifetime_test.inc"
#include "rp1_dma_test.inc"

static void
__Rp1ApertureBoundary(
    _In_ const struct FdtPciHost* host,
    _In_ const struct PciBar*     bars,
    _In_ unsigned int            children)
{
    struct PciBar candidates[6];
    struct FdtRp1Range apertures[6];
    uint32_t count;

    CHECK(__Rp1CollectRanges(bars, apertures, &count) == OS_EOK && count == 2);
    g_rp1Children = 0;
    CHECK(FdtEnumerateRp1Children(host, apertures, count, __Rp1Count, NULL) == OS_EOK);
    CHECK(g_rp1Children == children);

    // No descriptions escape when assigned memory is absent, truncated or invalid.
    g_rp1Children = 0;
    CHECK(FdtEnumerateRp1Children(host, NULL, 0, __Rp1Count, NULL) == OS_EINVALPARAMS);
    CHECK(FdtEnumerateRp1Children(host, NULL, 1, __Rp1Count, NULL) == OS_EINVALPARAMS);
    apertures[0].Length = 1;
    CHECK(FdtEnumerateRp1Children(host, apertures, count, __Rp1Count, NULL) == OS_EINVALPARAMS);
    apertures[0].Length = 0;
    CHECK(FdtEnumerateRp1Children(host, apertures, count, __Rp1Count, NULL) == OS_EINVALPARAMS);
    apertures[0].Base = UINT64_MAX;
    apertures[0].Length = 2;
    CHECK(FdtEnumerateRp1Children(host, apertures, count, __Rp1Count, NULL) == OS_EINVALPARAMS);
    CHECK(g_rp1Children == 0);

    // BAR assignment and address-space selection belong to the live bus owner.
    memcpy(candidates, bars, sizeof(candidates));
    candidates[1].State = PciBarUnassigned;
    candidates[2].Space = 1;
    CHECK(__Rp1CollectRanges(candidates, apertures, &count) == OS_EOK && count == 0);
    candidates[1].CpuAddress = UINT64_MAX;
    candidates[1].Size = 2;
    CHECK(__Rp1CollectRanges(candidates, apertures, &count) == OS_EINVALPARAMS);
}

static void
__Rp1Acceptance(const struct FdtPciHost* host)
{
    struct DmStartupResult result;
    struct PciBar bars[6] = { 0 };
    struct FdtPciHost wrongHost = *host;
    struct Rp1Bus* bus = NULL;
    struct Rp1Bus* second = NULL;
    struct Rp1Child* usb0;
    struct Rp1Child* usb1;
    struct Rp1Child* gpio;
    struct Rp1Child* ethernet;
    struct FdtResources rp1;
    uint8_t* property;
    uint32_t saved;
    unsigned int count;
    PciHost_t pciHost = { 0 };
    PciNativeHeader_t header = {
        .VendorId = RP1_VENDOR_ID,
        .DeviceId = RP1_DEVICE_ID,
        .Revision = 0
    };
    PciDevice_t endpoint = { .Host = &pciHost, .Header = &header, .Bus = 1 };
    struct PciFunctionResources resources = { .Firmware = host };
    const struct PciFunctionHandler* handler;
    void* attachment = NULL;
    struct Rp1Bus* published;
    struct Rp1Child* publishedUsb;
    PlatformDevice_t* description;
    unsigned int failure;
    unsigned int waiting;
    unsigned int publications = g_publicationCount;
    unsigned int bindings = g_bindingCount;

    bars[1] = (struct PciBar) { .BusAddress = 0, .CpuAddress = 0x1f00000000ULL, .Size = 0x400000, .Space = 2, .State = PciBarAssigned };
    bars[2] = (struct PciBar) { .BusAddress = 0x400000, .CpuAddress = 0x1f00400000ULL, .Size = 0x10000, .Space = 2, .State = PciBarAssigned };
    CHECK(__FixtureRp1Bus(host, bars, &bus) == OS_EOK);
    CHECK(bus != NULL && bus->ChildCount > 6);
    count = bus->ChildCount;
    __Rp1ApertureBoundary(host, bars, count);
    handler = PciFunctionHandlerFind(&endpoint);
    CHECK(handler == &g_rp1PciHandler && handler->LockPciSettings);
    header.VendorId++;
    CHECK(PciFunctionHandlerFind(&endpoint) == NULL);
    header.VendorId--;
    header.DeviceId++;
    CHECK(PciFunctionHandlerFind(&endpoint) == NULL);
    header.DeviceId--;
    endpoint.IsBridge = 1;
    CHECK(PciFunctionHandlerFind(&endpoint) == NULL);
    endpoint.IsBridge = 0;
    // The PCI revision does not tell the RP1 revision, so it is not matched.
    // The runtime checks the SYSINFO chip ID instead (rp1_runtime_test.c).
    header.Revision = 2;
    CHECK(PciFunctionHandlerFind(&endpoint) == handler);
    header.Revision = 0;
    resources.Firmware = NULL;
    CHECK(handler->Attach(&endpoint, &resources, &attachment) == OS_ENOENT);
    CHECK(attachment == NULL);
    resources.Firmware = host;
    endpoint.Slot = 1;
    CHECK(handler->Attach(&endpoint, &resources, &attachment) == OS_ENOENT);
    CHECK(attachment == NULL);
    endpoint.Slot = 0;
    CHECK(handler->Attach(&endpoint, &resources, &attachment) != OS_EOK);
    CHECK(attachment == NULL);
    resources.Bars[1] = bars[1];
    resources.Bars[2] = bars[2];
    list_construct(&endpoint.Children);
    endpoint.Handler = handler;
    endpoint.Resources = resources;
    CHECK(handler->Attach(&endpoint, &resources, &attachment) == OS_EOK);
    CHECK(attachment != NULL && g_publicationCount == publications);
    endpoint.Attachment = attachment;
    // Use a real registered parent so the normal PCI publication path owns
    // the endpoint and can roll back every partial RP1 child publication.
    PciDevice_t root = { .Host = &pciHost, .IsBridge = 1 };
    list_construct(&root.Children);
    pciHost.RootDevice = &root;
    endpoint.Parent = &root;
    ELEMENT_INIT(&endpoint.ChildHeader, 0, &endpoint);
    list_append(&root.Children, &endpoint.ChildHeader);
    g_failRp1Runtime = OS_ENOTSUPPORTED;
    PciPublishDevice(&root, &result);
    CHECK(result.Status == OS_ENOTSUPPORTED);
    CHECK(g_publicationCount == publications + count + 2 && g_bindingCount == bindings);
    CHECK(DmPublicationIsFinished(&pciHost.Publication.Group));
    CHECK(PciUnpublishDevice(&root) == OS_EOK);
    CHECK(g_publicationCount == publications);
    g_failRp1Runtime = 0;
    for (failure = 1; failure <= count + 2; failure++) {
        g_failPublication = failure;
        PciPublishDevice(&root, &result);
        CHECK(result.Status == OS_EOOM);
        CHECK(g_publicationCount == publications);
        CHECK(root.DeviceId == UUID_INVALID && endpoint.DeviceId == UUID_INVALID);
        CHECK(g_bindingCount == bindings);
    }
    g_failPublication = 0;
    g_expectedPublicationCount = publications + count + 2;
    g_failBinding = 2;
    PciPublishDevice(&root, &result);
    CHECK(result.Status == OS_EOOM);
    CHECK(g_publicationCount == publications + count + 2);
    CHECK(g_bindingCount == bindings + 1);
    g_lastDmaHostStart = UUID_INVALID;
    PciPublishDevice(&root, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_publicationCount == publications + count + 2);
    // The start of the RP1 runtime is admitted by the DMA host of the
    // children, which is the RP1 function.
    CHECK(g_lastDmaHostStart == endpoint.DeviceId && endpoint.DeviceId != root.DeviceId);
    // Every child has the plan of its own node. A child that names a clock or
    // a pin state of the rp1 driver's blocks waits for those owners, so it is
    // published and not bound. A child whose plan is empty, such as
    // usb@300000, is bound at once.
    published = attachment;
    waiting = 0;
    for (struct Rp1Child* child = published->Children; child != NULL; child = child->Next) {
        CHECK(child->Consumer.Binding == DmConsumerBindingAllowed || child->Consumer.PlanCount != 0);
        waiting += child->Consumer.Binding == DmConsumerBindingWaiting;
    }
    CHECK(g_bindingCount == bindings + count - waiting);
    CHECK(__Rp1Find(published, "ethernet@100000")->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(__Rp1Find(published, "usb@300000")->Consumer.Binding == DmConsumerBindingAllowed);
    publishedUsb = __Rp1Find(published, "usb@200000");
    CHECK(publishedUsb != NULL && publishedUsb->DeviceId != UUID_INVALID);
    description = (PlatformDevice_t*)g_published[publishedUsb->DeviceId];
    CHECK(description->Base.ParentId == endpoint.DeviceId);
    CHECK(g_published[endpoint.DeviceId]->ParentId == root.DeviceId);
    CHECK(description->Base.Length == sizeof(*description) && description->Pending == 0);
    CHECK(description->CompatibleLength == publishedUsb->Firmware.CompatibleLength);
    CHECK(!memcmp(description->Compatibles, publishedUsb->Firmware.Compatible,
        description->CompatibleLength));
    CHECK(description->Compatibles != publishedUsb->Firmware.Compatible);
    CHECK(description->Registers[0].Base == 0x1f00200000ULL);
    CHECK(description->Interrupts[0].Number == 31 && description->Interrupts[0].Type == 1);
    PciPublishDevice(&root, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_publicationCount == publications + count + 2 && g_bindingCount == bindings + count - waiting);
    g_expectedPublicationCount = 0;
    g_busyRp1Removal = 1;
    CHECK(PciUnpublishDevice(&root) == OS_EBUSY);
    CHECK(publishedUsb->DeviceId != UUID_INVALID);
    g_busyRp1Removal = 0;
    CHECK(PciUnpublishDevice(&root) == OS_EOK);
    PciCriticalSectionEnter();
    CHECK(handler->Destroy(attachment) == OS_EOK);
    PciCriticalSectionLeave();
    CHECK(g_publicationCount == publications);
    usb0 = __Rp1Find(bus, "usb@200000");
    usb1 = __Rp1Find(bus, "usb@300000");
    gpio = __Rp1Find(bus, "gpio@d0000");
    ethernet = __Rp1Find(bus, "ethernet@100000");
    CHECK(usb0 && usb1 && gpio && ethernet);
    __Rp1DmaAcceptance(host, bus);
    __Rp1DmaTopology();
    CHECK(usb0->Firmware.Interrupts[0].Number == 31 && usb0->Firmware.Interrupts[0].Type == 1);
    CHECK(usb1->Firmware.Interrupts[0].Number == 36 && usb1->Firmware.Interrupts[0].Type == 1);
    CHECK(usb0->Firmware.Registers[0].Base == 0x1f00200000ULL);
    CHECK(usb1->Firmware.Registers[0].Base == 0x1f00300000ULL);
    CHECK(gpio->Firmware.RegisterCount == 3 && gpio->Firmware.InterruptCount == 3);
    CHECK(gpio->Firmware.Interrupts[0].Number == 0 && gpio->Firmware.Interrupts[2].Number == 2);
    CHECK(ethernet->Firmware.Interrupts[0].Number == 6 && ethernet->Firmware.Interrupts[0].Type == 4);
    CHECK(__Rp1Find(bus, "serial@34000") == NULL);
    CHECK(__Rp1Find(bus, "ethernet-phy@1") == NULL);
    CHECK(__Rp1Find(bus, "shmem@ff00") == NULL);
    CHECK(__Rp1Find(bus, "sram@400000") != NULL);
    CHECK(__FixtureRp1Bus(host, bars, &second) == OS_EOK);
    CHECK(second->Children != bus->Children);
    Rp1BusDestroy(second);
    second = NULL;

    __Rp1LeaveOut(host, bars, bus);

    // The BARs must cover the ranges of the bus. A BAR that is too small,
    // missing or in the wrong place is a fault of the bus, and no child is used.
    g_rp1Children = 0;
    bars[1].Size--;
    CHECK(__FixtureChildren(host, bars, __Rp1Count, NULL) == OS_EINVALPARAMS);
    bars[1].Size++;
    bars[2].Size--;
    CHECK(__FixtureChildren(host, bars, __Rp1Count, NULL) == OS_EINVALPARAMS);
    bars[2].Size = 0;
    CHECK(__FixtureRp1Bus(host, bars, &second) == OS_EINVALPARAMS && second == NULL);
    bars[2].Size = 0x10000;
    bars[2].CpuAddress += 0x10000;
    CHECK(__FixtureChildren(host, bars, __Rp1Count, NULL) == OS_EINVALPARAMS);
    bars[2].CpuAddress -= 0x10000;
    CHECK(g_rp1Children == 0);
    wrongHost.NodeOffset++;
    CHECK(__FixtureChildren(&wrongHost, bars, __Rp1Count, NULL) == OS_ENOENT);
    CHECK(g_rp1Children == 0);

    property = __Rp1Property(host, usb1->Firmware.NodeOffset, "interrupts");
    CHECK(property != NULL);
    saved = FdtReadBe32(property);
    __Word(property, 61);
    __Rp1LeftOut(host, bars, "usb@300000", count);
    __Word(property, saved);
    __Word(property + 4, 8);
    __Rp1LeftOut(host, bars, "usb@300000", count);
    __Word(property + 4, 1);

    property = __Rp1Property(host, usb1->Firmware.NodeOffset, "status");
    CHECK(property != NULL);
    memcpy(property, "fail", 5);
    CHECK(__FixtureRp1Bus(host, bars, &second) == OS_EOK);
    CHECK(second->ChildCount == count - 1 && __Rp1Find(second, "usb@300000") == NULL);
    Rp1BusDestroy(second);
    second = NULL;
    memcpy(property, "okay", 5);

    property = __Rp1Property(host, gpio->Firmware.NodeOffset, "phandle");
    saved = FdtReadBe32(property);
    __Word(property, gpio->Firmware.Controller);
    CHECK(__FixtureChildren(host, bars, __Rp1Count, NULL) == OS_EINVALPARAMS);
    CHECK(g_rp1Children == 0);
    __Word(property, saved);

    property = __Rp1Property(host, usb1->Firmware.NodeOffset, "reg");
    saved = FdtReadBe32(property + 12);
    __Word(property + 12, 0);
    __Rp1LeftOut(host, bars, "usb@300000", count);
    __Word(property + 12, saved);

    wrongHost = *host;
    __TreeFixtureFor(wrongHost.Tree)->Length--;
    CHECK(__FixtureChildren(&wrongHost, bars, __Rp1Count, NULL) != OS_EOK);
    __TreeFixtureFor(wrongHost.Tree)->Length++;
    CHECK(g_rp1Children == 0);

    // The ranges of the bus translate every child. With a bad entry no child is
    // used.
    CHECK(__RefreshFixture(host->Tree) == OS_EOK);
    CHECK(FdtFindResources(host->Tree,
        gpio->Firmware.Controller, &rp1) == OS_EOK);
    saved = FdtReadBe32(rp1.Ranges + 24);
    __Word((uint8_t*)rp1.Ranges + 24, 0);
    CHECK(__FixtureChildren(host, bars, __Rp1Count, NULL) == OS_EINVALPARAMS);
    CHECK(g_rp1Children == 0);
    __Word((uint8_t*)rp1.Ranges + 24, saved);

    // Model firmware relocating its PCI target and the endpoint's assigned BARs.
    __Word((uint8_t*)rp1.Ranges + 16, 0x800000);
    bars[1].CpuAddress += 0x800000;
    bars[2].CpuAddress += 0x800000;
    CHECK(__FixtureRp1Bus(host, bars, &second) == OS_EOK);
    CHECK(__Rp1Find(second, "usb@200000")->Firmware.Registers[0].Base == 0x1f00a00000ULL);
    Rp1BusDestroy(second);
    __Word((uint8_t*)rp1.Ranges + 16, 0);
    Rp1BusDestroy(bus);
    puts("RP1 firmware: resources, handler matching, attachment failures and publication rollback passed");
}

#ifndef __OSCONFIG_HAS_LEGACY_PCI
static void
__Rp1ScannerAcceptance(const struct FdtPciHost* host)
{
    struct DmStartupResult result;
    struct FdtResources rp1;
    struct Rp1Bus* inventory;
    struct PciBar bars[6] = { 0 };
    struct FdtTree* mapping;
    PciHost_t* bus;
    PciDevice_t* endpoint;
    unsigned int registrations = g_driverRegistrations;
    unsigned int unmaps = g_firmwareUnmaps;
    unsigned int writes;
    unsigned int publications;
    uint64_t bridgeResetBase = g_bridgeResetBase;
    uint64_t rescalBase = g_rescalBase;

    bars[1] = (struct PciBar) { .BusAddress = 0, .CpuAddress = 0x1f00000000ULL, .Size = 0x400000, .Space = 2, .State = PciBarAssigned };
    bars[2] = (struct PciBar) { .BusAddress = 0x400000, .CpuAddress = 0x1f00400000ULL, .Size = 0x10000, .Space = 2, .State = PciBarAssigned };
    CHECK(__FixtureRp1Bus(host, bars, &inventory) == OS_EOK);
    CHECK(FdtFindResources(host->Tree,
        inventory->Children->Firmware.Controller, &rp1) == OS_EOK);
    Rp1BusDestroy(inventory);
    __Word((uint8_t*)rp1.Ranges + 16, 0x800000);
    __Bcm2712Model();
    g_bcmRegisters[0x8008 / 4] = 0x02000002;
    memset(&g_bcmRegisters[0x8010 / 4], 0, 6 * 4);
    memset(g_barMasks, 0, sizeof(g_barMasks));
    g_bcmRegisters[0x8014 / 4] = 0x800000;
    g_bcmRegisters[0x8018 / 4] = 0xc00000;
    g_barMasks[1] = 0xffc00000;
    g_barMasks[2] = 0xffff0000;
    list_construct(&g_pciRoots);
    list_construct(&g_pciDevices);
    mapping = __RetainFixture(host->Tree);
    g_failRp1Allocation = 1;
    __OnFdtPciHost(host, mapping);
    FdtTreeRelease(mapping);
    CHECK(g_pciRoots.count == 1 && g_pciDevices.count == 2);
    bus = ((PciDevice_t*)g_pciRoots.head->value)->Host;
    endpoint = ((PciDevice_t*)bus->RootDevice->Children.head->value)->Children.head->value;
    CHECK(endpoint->Handler == &g_rp1PciHandler && endpoint->Attachment == NULL);
    CHECK(endpoint->AttachmentStatus == OS_EOOM && !PciDeviceAllowsDriverBinding(endpoint));
    writes = g_bcmWrites + g_bridgeWrites;
    publications = g_publicationCount;
    PciPublishDevice(bus->RootDevice, &result);
    CHECK(result.Status == OS_EOOM);
    CHECK(g_publicationCount == publications && g_bcmWrites + g_bridgeWrites == writes);
    g_failRp1Allocation = 0;
    PciPublishDevice(bus->RootDevice, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(endpoint->Attachment != NULL && endpoint->AttachmentStatus == OS_EOK);
    CHECK(g_bcmWrites + g_bridgeWrites == writes);
    CHECK(__Rp1Find(endpoint->Attachment, "usb@200000")->Firmware.Registers[0].Base == 0x1f00a00000ULL);
    CHECK(atomic_load(&mapping->References) == 2);
    PciPublishDevice(bus->RootDevice, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_driverRegistrations == registrations);
    // RP1 remains owned by its function handler on repeated publication.
    PciPublishDevice(bus->RootDevice, &result);
    CHECK(result.Status == OS_EOK);
    CHECK(g_driverRegistrations == registrations);
    CHECK(!(g_bcmRegisters[0x8004 / 4] & PCI_COMMAND_BUSMASTER));
    CHECK(g_bcmRegisters[0x8014 / 4] == 0x800000);
    CHECK(g_bcmRegisters[0x8018 / 4] == 0xc00000);
    PciHostDestroy(bus);
    CHECK(g_pciRoots.count == 0 && g_pciDevices.count == 0);
    CHECK(g_firmwareUnmaps == unmaps);
    __Word((uint8_t*)rp1.Ranges + 16, 0);
    g_bcmIo = NULL;
    g_model2712 = 0;
    g_bridgeResetBase = bridgeResetBase;
    g_rescalBase = rescalBase;
    puts("RP1 PCI integration: assigned BAR probe, child inventory, activation gate and teardown passed");
}
#endif
