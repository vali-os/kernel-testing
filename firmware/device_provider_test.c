#include "../../services/deviced/core/io.c"
#include <stdlib.h>

static void* __RegistrationCalloc(size_t count, size_t size);
#define calloc __RegistrationCalloc
#define __OSCONFIG_NODRIVERS
static oserr_t __TestRemoveDeviceDma(uuid_t device);
#define DmDmaRemoveDevice __TestRemoveDeviceDma
#ifndef DMA_REGISTRY_SOURCE
#define DMA_REGISTRY_SOURCE "../../services/deviced/core/devices.c"
#endif
#include DMA_REGISTRY_SOURCE
#undef DmDmaRemoveDevice
// The mutation run substitutes only the DMA registry implementation.
#ifndef DMA_DEVICE_SOURCE
#define DMA_DEVICE_SOURCE "../../services/deviced/core/dma-device.c"
#endif
#include DMA_DEVICE_SOURCE
#include "../../services/deviced/core/dma.c"
#undef calloc
static void* __PublicationCalloc(size_t count, size_t size);
static oserr_t __PublicationBind(uuid_t id);
#define calloc __PublicationCalloc
#define DmDeviceEnableDriverBinding __PublicationBind
// Kernel registration is exercised by dma_service_test. This fixture keeps
// publication/registry failure injection independent of the manager transport.
static unsigned int g_publicationDmaCalls;
static unsigned int g_failPublicationDmaAt;
static oserr_t __TestPublicationDma(uuid_t device)
{
    (void)device;
    g_publicationDmaCalls++;
    return g_publicationDmaCalls == g_failPublicationDmaAt ? OS_EOOM : OS_EOK;
}
#define DmDmaRegisterDevice __TestPublicationDma
#include "../../services/deviced/core/publication.c"
#undef DmDmaRegisterDevice
#undef DmDeviceEnableDriverBinding
#undef calloc
#ifndef PCI_DEVICE_SOURCE
#define PCI_DEVICE_SOURCE "../../services/deviced/bus/pci/device.c"
#endif
#include PCI_DEVICE_SOURCE
#include <firmware/bindings/pci.h>
#include "../../services/deviced/bus/pci/config.c"
#include "../../services/deviced/bus/pci/isolation.c"
#include "../../services/deviced/bus/pci/dma.c"
#include "../../services/deviced/bus/pci/msi.c"
#include "../../services/deviced/bus/pci/msix.c"
#include "../../services/deviced/bus/rp1/rp1.c"
#include "../../services/deviced/bus/rp1/child.c"
#include "../../services/deviced/bus/rp1/publish.c"
#include "../../services/deviced/bus/rp1/child-resources.c"
#include "../../services/deviced/dependency/owners.c"
#include "../../services/deviced/dependency/consumer/plan.c"
#include "../../services/deviced/dependency/consumer/prepare.c"
#include "../../services/deviced/dependency/consumer/clock.c"
#include "../../services/deviced/dependency/consumer/supply.c"
#include "../../services/deviced/dependency/consumer/requests.c"
#include "../../services/deviced/firmware/tree/resources.c"
#include "../../librt/libds/list.c"
#include <stdio.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static void __AssignDriver(uuid_t device, uint64_t principal)
{
    DmDevice_t* entry = DmDeviceFindLocked(device);
    CHECK(entry != NULL);
    entry->DriverId = 99;
    entry->DriverPrincipal = principal;
}

static void __CheckRp1RuntimeLock(struct Rp1Bus* bus, int needsPci);
#include "rp1_runtime_stub.inc"

static bool g_pauseStopRequest;
static DmDevice_t* g_pausedStopDevice;

static oserr_t __TestRemoveDeviceDma(uuid_t deviceId)
{
    oserr_t status = DmDmaRemoveDevice(deviceId);
    if (status != OS_EOK) return status;
    if (g_pauseStopRequest) {
        // Model a StopDma callback admitted after removal dropped the registry
        // mutex. Keep its counted request until the test resumes cleanup.
        usched_mtx_lock(&g_dmDevicesLock);
        g_pausedStopDevice = DmDeviceFindLocked(deviceId);
        g_pausedStopDevice->ActiveRequests++;
        usched_mtx_unlock(&g_dmDevicesLock);
    }
    return OS_EOK;
}

static unsigned int g_registryLocks;
static unsigned int g_pciLocks;
static struct usched_mtx* g_rp1Locks[8];
static unsigned int g_rp1LockDepth;
static unsigned int g_rp1LockEntries;
static unsigned int g_forgotten;
static int g_failAllocation;

static void
__CheckRp1RuntimeLock(
    _In_ struct Rp1Bus* bus,
    _In_ int            needsPci)
{
    if (needsPci) {
        CHECK(g_pciLocks == 1);
    }
    CHECK(g_rp1LockDepth != 0);
    CHECK(g_rp1Locks[g_rp1LockDepth - 1] == &bus->Lock);
}

// This fixture exercises bus control, not interrupt transport discovery.
// Only the test of a function's message controller lets a query reach it.
static int g_msiQueryAllowed;

int
PciIsMsiAvailable(void)
{
    CHECK(g_msiQueryAllowed);
    return 1;
}

// The kernel's answer to a PciFunction query: 5000 plus the requester ID on
// OS_EOK. The kernel may wait for the SMMU start, so the PCI critical section
// must not be held.
static oserr_t                              g_functionControllerStatus = OS_ENOTSUPPORTED;
static unsigned int                         g_functionQueries;
static InterruptMessageControllerIdentity_t g_lastFunctionQuery;

oserr_t
DeviceInterruptMessageControllerResolve(
    _In_  const InterruptMessageControllerIdentity_t* query,
    _Out_ uuid_t*                                     idOut)
{
    CHECK(g_pciLocks == 0);
    CHECK(query->Version == 1 && query->Kind == InterruptMessageControllerKindPciFunction);
    g_functionQueries++;
    g_lastFunctionQuery = *query;
    if (g_functionControllerStatus == OS_EOK) {
        *idOut = 5000 + query->RequesterId;
    }
    return g_functionControllerStatus;
}

oserr_t
PciMsixDeviceProbe(
    _In_ struct PciDevice* device)
{
    (void)device;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

oserr_t
PciMsixDeviceControl(
    _In_ struct PciDevice* device,
    _In_ const struct PciInterruptRequest* request)
{
    (void)device;
    (void)request;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// Capture only the operation being asserted; unrelated fixtures may also warn.
static struct {
    enum OSSysLogLevel Level;
    char Text[256];
} g_diagnostics[32];
static unsigned int g_diagnosticCount;
static int g_captureDiagnostics;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    va_list arguments;

    if (!g_captureDiagnostics ||
        (level != OSSYSLOGLEVEL_WARNING && level != OSSYSLOGLEVEL_ERROR)) {
        return;
    }
    CHECK(g_diagnosticCount < sizeof(g_diagnostics) / sizeof(g_diagnostics[0]));
    g_diagnostics[g_diagnosticCount].Level = level;
    va_start(arguments, format);
    vsnprintf(g_diagnostics[g_diagnosticCount].Text,
        sizeof(g_diagnostics[g_diagnosticCount].Text), format, arguments);
    va_end(arguments);
    g_diagnosticCount++;
}

static void
__CaptureDiagnostics(void)
{
    g_diagnosticCount = 0;
    g_captureDiagnostics = 1;
}

static int
__HasDiagnostic(
    _In_ enum OSSysLogLevel level,
    _In_ const char* text)
{
    unsigned int index;

    for (index = 0; index < g_diagnosticCount; index++) {
        if (g_diagnostics[index].Level == level &&
            strstr(g_diagnostics[index].Text, text) != NULL) {
            return 1;
        }
    }
    return 0;
}

/** Records which object receives a request and when its reference is released. */
struct __TestProvider {
    uuid_t DeviceId;
    struct DmPublicationGroup* Group;
    unsigned int References;
    unsigned int Retains;
    unsigned int Releases;
    unsigned int Controls;
    unsigned int RegisterRequests;
    int FailRetain;
    int RemoveDuringRequest;
    size_t Value;
};

static void*
__RegistrationCalloc(
    size_t count,
    size_t size)
{
    if (g_failAllocation) {
        return NULL;
    }
    return calloc(count, size);
}

void
usched_mtx_init(
    struct usched_mtx* mutex,
    int type)
{
    (void)type;
    memset(mutex, 0, sizeof(*mutex));
}

void
usched_mtx_lock(
    struct usched_mtx* mutex)
{
    unsigned int index;

    if (mutex == &g_dmDmaLock) {
        CHECK(mutex->references == 0 && g_registryLocks == 0 && g_rp1LockDepth == 0);
        mutex->references = 1;
        return;
    }
    if (mutex == &g_dmDevicesLock) {
        CHECK(g_registryLocks == 0 && g_rp1LockDepth == 0);
        g_registryLocks++;
        return;
    }
    CHECK(g_registryLocks == 0 && g_rp1LockDepth < 8);
    for (index = 0; index < g_rp1LockDepth; index++) {
        CHECK(g_rp1Locks[index] != mutex);
    }
    g_rp1Locks[g_rp1LockDepth++] = mutex;
    g_rp1LockEntries++;
}

void
usched_mtx_unlock(
    struct usched_mtx* mutex)
{
    if (mutex == &g_dmDmaLock) {
        CHECK(mutex->references == 1 && g_registryLocks == 0 && g_rp1LockDepth == 0);
        mutex->references = 0;
        return;
    }
    if (mutex == &g_dmDevicesLock) {
        CHECK(g_registryLocks == 1 && g_rp1LockDepth == 0);
        g_registryLocks--;
        return;
    }
    CHECK(g_rp1LockDepth != 0 && g_rp1Locks[g_rp1LockDepth - 1] == mutex);
    g_rp1LockDepth--;
}

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    memset(lock, 0, sizeof(*lock));
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    CHECK(lock->next == lock->current);
    lock->next++;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    lock->current++;
}

void
PciCriticalSectionEnter(void)
{
    CHECK(g_pciLocks == 0 && g_registryLocks == 0 && g_rp1LockDepth == 0);
    g_pciLocks++;
}

void
PciCriticalSectionLeave(void)
{
    CHECK(g_pciLocks == 1);
    g_pciLocks--;
}

void
DmDriverForgetDevice(
    uuid_t deviceId)
{
    CHECK(g_registryLocks == 0);
    CHECK(DmDeviceFindLocked(deviceId) == NULL);
    g_forgotten++;
}

static oserr_t
__ProviderRetain(
    _In_ void* context)
{
    struct __TestProvider* provider = context;

    CHECK(g_registryLocks == 0);
    provider->Retains++;
    if (provider->FailRetain) {
        return OS_EUNKNOWN;
    }
    provider->References++;
    return OS_EOK;
}

static void
__ProviderRelease(
    _In_ void* context)
{
    struct __TestProvider* provider = context;

    CHECK(g_registryLocks == 0 && provider->References != 0);
    provider->References--;
    provider->Releases++;
}

static void
__RemoveDuringRequest(
    _In_ struct __TestProvider* provider)
{
    unsigned int forgotten = g_forgotten;
    char diagnostic[256];

    // Group tests must remove earlier siblings too while this request is active.
    if (provider->Group != NULL) {
        __CaptureDiagnostics();
        CHECK(DmPublicationRemove(provider->Group) == OS_EBUSY);
        g_captureDiagnostics = 0;
        snprintf(diagnostic, sizeof(diagnostic),
            "DmPublicationRemove: device %u removal failed: %u; keeping remaining entries",
            provider->DeviceId, OS_EBUSY);
        CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
        CHECK(provider->Group->State == DmPublicationRemoving);
        CHECK(DmPublicationEnableBinding(provider->Group) == OS_EBUSY);
        CHECK(DmPublicationFinish(provider->Group) == OS_EBUSY);
        // A sibling was removed before reaching the busy provider.
        forgotten++;
    } else {
        CHECK(DmDeviceDestroy(provider->DeviceId) == OS_EBUSY);
    }
    CHECK(provider->References == 1 && provider->Releases == 0);
    CHECK(g_forgotten == forgotten);
    CHECK(!DmDeviceIsBindable(provider->DeviceId));
    CHECK(DmDeviceEnableDriverBinding(provider->DeviceId) == OS_EBUSY);
}

static oserr_t
__FirstControl(
    _In_ void* context,
    _In_ uuid_t principal,
    _In_ enum OSIOCtlRequest request,
    _In_ void* buffer,
    _In_ size_t length)
{
    struct __TestProvider* provider = context;

    CHECK(g_registryLocks == 0 && provider->References == 1);
    CHECK(principal == 700);
    CHECK(request == OSIOCTLREQUEST_BUS_CONTROL);
    CHECK(buffer != NULL && length == sizeof(struct OSIOCtlBusControl));
    provider->Controls++;
    if (provider->RemoveDuringRequest) {
        __RemoveDuringRequest(provider);
    }
    return OS_EOK;
}

static oserr_t
__SecondControl(
    _In_ void* context,
    _In_ uuid_t principal,
    _In_ enum OSIOCtlRequest request,
    _In_ void* buffer,
    _In_ size_t length)
{
    struct __TestProvider* provider = context;

    CHECK(g_registryLocks == 0 && provider->References == 1);
    (void)request;
    CHECK(principal == 700);
    (void)buffer;
    (void)length;
    provider->Controls += 10;
    return OS_ENOTSUPPORTED;
}

static oserr_t
__ProviderAccessRegister(
    _In_ void* context,
    _In_ int direction,
    _In_ unsigned int reg,
    _InOut_ size_t* value,
    _In_ size_t width)
{
    struct __TestProvider* provider = context;

    CHECK(g_registryLocks == 0 && provider->References == 1);
    CHECK(reg == 12 && width == 4);
    provider->RegisterRequests++;
    if (provider->RemoveDuringRequest) {
        __RemoveDuringRequest(provider);
    }
    if (direction == DEVICEMANAGER_IOCTL_EXT_READ) {
        *value = provider->Value;
    } else {
        provider->Value = *value;
    }
    return OS_EOK;
}

static const struct DmDeviceBusOperations g_firstOperations = {
    .AddReference = __ProviderRetain,
    .Release = __ProviderRelease,
    .Control = __FirstControl,
    .AccessRegister = __ProviderAccessRegister
};

static const struct DmDeviceBusOperations g_secondOperations = {
    .AddReference = __ProviderRetain,
    .Release = __ProviderRelease,
    .Control = __SecondControl
};

static Device_t*
__NewDescription(void)
{
    Device_t* description = calloc(1, sizeof(*description));

    CHECK(description != NULL);
    description->Length = sizeof(*description);
    return description;
}

static void
__TestProviders(void)
{
    struct __TestProvider first = { .Value = 0x12345678 };
    struct __TestProvider second = { 0 };
    struct DmDeviceRegistration registration = {
        .Description = __NewDescription(),
        .Kind = DmDeviceDescriptionGeneric,
        .Bus = { .Operations = &g_firstOperations, .Context = &first }
    };
    struct OSIOCtlBusControl control = { 0 };
    size_t value = 0;
    unsigned int mode;
    char diagnostic[256];

    CHECK(DmDeviceCreateWithBus(&registration, 0, &first.DeviceId) == OS_EOK);
    __AssignDriver(first.DeviceId, 700);
    registration.Description = __NewDescription();
    registration.Bus.Operations = &g_secondOperations;
    registration.Bus.Context = &second;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &second.DeviceId) == OS_EOK);
    __AssignDriver(second.DeviceId, 700);
    CHECK(first.References == 1 && second.References == 1);
    CHECK(DmHandleIoctl(700, first.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
        &control, sizeof(control)) == OS_EOK);
    __CaptureDiagnostics();
    CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
        &control, sizeof(control)) == OS_ENOTSUPPORTED);
    g_captureDiagnostics = 0;
    snprintf(diagnostic, sizeof(diagnostic),
        "DmHandleIoctl: device %u caller 700 request 0x%x failed: %u",
        second.DeviceId, OSIOCTLREQUEST_BUS_CONTROL, OS_ENOTSUPPORTED);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    CHECK(first.Controls == 1 && second.Controls == 10);
    CHECK(DmHandleIoctl(700, first.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
        &control, sizeof(control) - 1) == OS_EINVALPARAMS);
    CHECK(first.Controls == 1);
    CHECK(DmHandleIoctl2(700, first.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        12, 0, 4, &value) == OS_EOK && value == first.Value);
    CHECK(DmHandleIoctl2(700, first.DeviceId, DEVICEMANAGER_IOCTL_EXT_WRITE,
        12, 99, 4, &value) == OS_EOK && first.Value == 99);
    CHECK(DmHandleIoctl2(700, second.DeviceId, 0, 0, 55, 4, &value) == OS_ENOTSUPPORTED);
    CHECK(value == 55 && second.RegisterRequests == 0);
    // Retired DMA ioctl slots now carry Ethernet requests. Both must reach the
    // assigned device's bus callback, whose status is returned unchanged.
    CHECK(OSIOCTLREQUEST_ETHERNET_CONFIG == (7 | __IOCTL_IN));
    CHECK(OSIOCTLREQUEST_ETHERNET_PHY_RESET == 8);
    CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_ETHERNET_CONFIG,
        &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(second.Controls == 20);
    CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_ETHERNET_PHY_RESET,
        &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(second.Controls == 30);
    CHECK(DmHandleIoctl(701, second.DeviceId, OSIOCTLREQUEST_ETHERNET_CONFIG,
        &value, sizeof(value)) == OS_EPERMISSIONS);
    CHECK(second.Controls == 30);
    CHECK(DmDeviceDestroy(second.DeviceId) == OS_EOK);
    CHECK(second.References == 0 && second.Releases == 1);
    CHECK(DmDeviceDestroy(first.DeviceId) == OS_EOK);
    CHECK(first.References == 0 && first.Releases == 1);

    for (mode = 0; mode < 2; mode++) {
        memset(&first, 0, sizeof(first));
        first.RemoveDuringRequest = 1;
        registration.Description = __NewDescription();
        registration.Bus.Operations = &g_firstOperations;
        registration.Bus.Context = &first;
        CHECK(DmDeviceCreateWithBus(&registration, DEVICE_REGISTER_FLAG_LOADDRIVER,
            &first.DeviceId) == OS_EOK);
        __AssignDriver(first.DeviceId, 700);
        if (mode == 0) {
            CHECK(DmHandleIoctl(700, first.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
                &control, sizeof(control)) == OS_EOK);
        } else {
            CHECK(DmHandleIoctl2(700, first.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
                12, 0, 4, &value) == OS_EOK);
        }
        // Lifecycle calls cannot re-enter a bus callback. Check later requests
        // only after the earlier dispatch has released its lifecycle scope.
        CHECK(DmHandleIoctl(700, first.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
            &control, sizeof(control)) == OS_EBUSY);
        CHECK(DmHandleIoctl2(700, first.DeviceId, 0, 0, 0, 4, &value) == OS_EBUSY);
        CHECK(first.References == 1 && first.Releases == 0);
        CHECK(DmDeviceDestroy(first.DeviceId) == OS_EOK);
        CHECK(first.References == 0 && first.Releases == 1);
        CHECK(DmHandleIoctl2(700, first.DeviceId, 0, 0, 0, 4, &value) == OS_ENOENT);
    }
}

static void
__TestRegistrationFailures(void)
{
    struct __TestProvider provider = { 0 };
    struct DmDeviceRegistration registration = {
        .Description = __NewDescription(),
        .Kind = DmDeviceDescriptionBus,
        .Bus = { .Operations = &g_firstOperations, .Context = &provider }
    };
    struct DmDeviceBusOperations incomplete = g_firstOperations;
    uuid_t id = 123;
    uuid_t parentId;
    uuid_t childId;
    Device_t* child;
    Device_t* rejected;
    char diagnostic[256];

    CHECK(DmDeviceCreateWithBus(&registration, 0, &id) == OS_EINVALPARAMS);
    CHECK(id == UUID_INVALID && provider.Retains == 0);
    registration.Kind = DmDeviceDescriptionGeneric;
    incomplete.Release = NULL;
    registration.Bus.Operations = &incomplete;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &id) == OS_EINVALPARAMS);
    CHECK(provider.Retains == 0);
    registration.Bus.Operations = &g_firstOperations;
    g_failAllocation = 1;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &id) == OS_EOOM);
    CHECK(provider.Retains == 0 && id == UUID_INVALID);
    g_failAllocation = 0;
    provider.FailRetain = 1;
    __CaptureDiagnostics();
    CHECK(DmDeviceCreateWithBus(&registration, 0, &id) == OS_EUNKNOWN);
    g_captureDiagnostics = 0;
    CHECK(provider.Retains == 1 && provider.Releases == 0 && provider.References == 0);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDeviceCreateWithBus: failed to add bus reference: %u", OS_EUNKNOWN);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    provider.FailRetain = 0;
    registration.Description->ParentId = 0x7fffffff;
    __CaptureDiagnostics();
    CHECK(DmDeviceCreateWithBus(&registration, 0, &id) == OS_ENOENT);
    g_captureDiagnostics = 0;
    CHECK(provider.Retains == 2 && provider.Releases == 1 && provider.References == 0);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDeviceCreateWithBus: parent %u is absent or being removed", 0x7fffffff);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    registration.Description->ParentId = UUID_INVALID;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &parentId) == OS_EOK);
    __AssignDriver(parentId, 700);
    child = __NewDescription();
    child->ParentId = parentId;
    CHECK(DmDeviceCreate(child, 0, &childId) == OS_EOK);
    CHECK(DmDeviceDestroy(parentId) == OS_EBUSY);
    CHECK(provider.References == 1);
    rejected = __NewDescription();
    rejected->ParentId = parentId;
    CHECK(DmDeviceCreate(rejected, 0, &id) == OS_ENOENT && id == UUID_INVALID);
    free(rejected);
    CHECK(DmDeviceDestroy(childId) == OS_EOK);
    CHECK(DmDeviceDestroy(parentId) == OS_EOK && provider.References == 0);
}

static void
__TestDescriptionsWithoutProviders(void)
{
    BusDevice_t* bus = calloc(1, sizeof(*bus));
    UsbDevice_t* usb = calloc(1, sizeof(*usb));
    PlatformDevice_t* platform = calloc(1, sizeof(*platform));
    struct OSIOCtlBusControl control = { 0 };
    uuid_t id;
    size_t value = 0;

    CHECK(bus != NULL && usb != NULL && platform != NULL);
    bus->Base.Length = sizeof(*bus);
    bus->Type = BusTypePci;
    CHECK(DmDeviceCreate(&bus->Base, 0, &id) == OS_EOK);
    CHECK(DmDeviceFindLocked(id)->Kind == DmDeviceDescriptionBus);
    __AssignDriver(id, 700);
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control)) == OS_ENOTSUPPORTED);
    CHECK(DmHandleIoctl2(700, id, 0, 0, 0, 4, &value) == OS_ENOTSUPPORTED);
    DmDeviceFindLocked(id)->DriverId = 17;
    CHECK(DmDeviceDestroy(id) == OS_EOK);
    usb->Base.Length = sizeof(*usb);
    CHECK(DmDeviceCreate(&usb->Base, 0, &id) == OS_EOK);
    CHECK(DmDeviceFindLocked(id)->Kind == DmDeviceDescriptionUsb);
    CHECK(DmDeviceDestroy(id) == OS_EOK);
    platform->Base.Length = sizeof(*platform);
    CHECK(DmDeviceCreate(&platform->Base, 0, &id) == OS_EINVALPARAMS);
    free(platform);
}

/** Records configuration accesses for two functions with the same PCI address. */
struct __PciRegisters {
    size_t Value;
    unsigned int Reads;
    unsigned int Writes;
};

static size_t
__ReadPciRegister(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t width)
{
    struct __PciRegisters* registers = host->OpContext;

    (void)bus; (void)slot; (void)function; (void)reg; (void)width;
    CHECK(g_pciLocks == 1);
    registers->Reads++;
    return registers->Value;
}

static void
__WritePciRegister(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    struct __PciRegisters* registers = host->OpContext;

    (void)bus; (void)slot; (void)function; (void)reg; (void)width;
    CHECK(g_pciLocks == 1);
    registers->Writes++;
    registers->Value = value;
}

static oserr_t g_pciDmaStatus;

static oserr_t
__TestPciDmaRoute(PciHost_t* host, struct PciDmaDescription* description)
{
    (void)host;
    CHECK(g_pciLocks == 1 && g_registryLocks == 0);
    description->CachePolicy = DmDmaCacheCoherent;
    description->Map.Count = 1;
    description->Map.Ranges[0] = (FdtDmaRange_t) {
        .PhysicalBase = 0x4000, .DeviceBase = 0x1000, .Length = 0x2000
    };
    return g_pciDmaStatus;
}

static void
__TestPciProvider(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadPciRegister,
        .Write = __WritePciRegister,
        .GetDmaDescription = __TestPciDmaRoute
    };
    static const struct PciFunctionHandler handler = { .LockPciSettings = 1 };
    struct __PciRegisters firstRegisters = { .Value = 0x11223344 };
    struct __PciRegisters secondRegisters = { .Value = 0x55667788 };
    PciHost_t firstHost = {
        .Identification = { .HostId = 17, .Segment = 1, .BusEnd = 1 },
        .Operations = &operations,
        .OpContext = &firstRegisters,
        .IsExtended = 1
    };
    PciHost_t secondHost = {
        .Identification = { .Segment = 2, .BusEnd = 1 },
        .Operations = &operations,
        .OpContext = &secondRegisters
    };
    PciDevice_t root = { .DeviceId = 117 };
    PciDevice_t first = { .Host = &firstHost, .Bus = 1, .Slot = 2 };
    PciDevice_t second = { .Host = &secondHost, .Bus = 1, .Slot = 2 };
    struct DmDeviceRegistration registration = {
        .Kind = DmDeviceDescriptionBus,
        .Bus = { .Operations = &g_pciDeviceBusOperations, .Context = &first }
    };
    struct OSIOCtlBusControl control = { .Flags = DEVICEMANAGER_IOCTL_ENABLE };
    BusDevice_t* description;
    DmDmaDescription_t route;
    DmDmaDescription_t savedRoute;
    struct DmDmaLease* lease = NULL;
    size_t value;
    unsigned int reads;
    unsigned int writes;

    // No PCI lookup list exists in this test. A description's address is not
    // consulted when choosing the function that handles the request.
    description = calloc(1, sizeof(*description));
    CHECK(description != NULL);
    description->Base.Length = sizeof(*description);
    description->Segment = 99;
    registration.Description = &description->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &first.DeviceId) == OS_EOK);
    __AssignDriver(first.DeviceId, 700);
    description = calloc(1, sizeof(*description));
    CHECK(description != NULL);
    description->Base.Length = sizeof(*description);
    registration.Description = &description->Base;
    registration.Bus.Context = &second;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &second.DeviceId) == OS_EOK);
    __AssignDriver(second.DeviceId, 700);
    CHECK(first.HostBusReferences == 1 && second.HostBusReferences == 1);
    firstHost.RootDevice = &root;

    // Route queries read the host's configured translation without touching
    // device registers. Active preparation must return the same description.
    CHECK(DmDeviceDescribeDma(first.DeviceId, &route) == OS_EOK);
    CHECK(route.DeviceId == first.DeviceId && route.HostId == 117);
    CHECK(route.AddressLimit == UINT64_MAX && route.CachePolicy == DmDmaCacheCoherent);
    CHECK(route.Map.Count == 1 && route.Map.Ranges[0].PhysicalBase == 0x4000);
    CHECK(route.Map.Ranges[0].DeviceBase == 0x1000 && route.Map.Ranges[0].Length == 0x2000);
    CHECK(route.RouteKind == DmDmaRouteKindDirect && route.Segment == 0 && route.RequesterId == 0);
    CHECK(firstRegisters.Reads == 0 && firstRegisters.Writes == 0);
    CHECK(DmDevicePrepareDmaForPrincipal(first.DeviceId, 700, &lease) == OS_EOK);
    CHECK(!memcmp(&route, DmDmaLeaseGetDescription(lease), sizeof(route)));
    DmDmaLeaseRelease(&lease);
    CHECK(firstRegisters.Reads == 0 && firstRegisters.Writes == 0);
    savedRoute = route;
    g_pciDmaStatus = OS_EUNKNOWN;
    CHECK(DmDeviceDescribeDma(first.DeviceId, &route) == OS_EUNKNOWN);
    CHECK(!memcmp(&route, &savedRoute, sizeof(route)));
    CHECK(firstRegisters.Reads == 0 && firstRegisters.Writes == 0);
    g_pciDmaStatus = OS_EOK;
    CHECK(DmHandleIoctl2(700, first.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        0x100, 0, 4, &value) == OS_EOK && value == 0x11223344);
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        0x10, 0, 4, &value) == OS_EOK && value == 0x55667788);
    // All valid byte/word/dword accesses to the standard header are mediated.
    // Denial must preserve the supplied value and avoid a configuration write.
    {
        unsigned int width;
        unsigned int offset;
        enum DeviceStage stage = DeviceStart;
        struct OSIOCtlBusControl enable = { .Flags = DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE };
        unsigned int before = secondRegisters.Writes;
        for (width = 1; width <= 4; width *= 2) {
            for (offset = 0; offset < 0x40; offset += width) {
                CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_WRITE,
                    offset, 42, width, &value) == OS_EPERMISSIONS && value == 42);
            }
        }
        CHECK(DmHandleIoctl2((1ULL << 32) | 700, second.DeviceId,
            DEVICEMANAGER_IOCTL_EXT_WRITE, 0x40, 42, 4, &value) == OS_EPERMISSIONS);
        CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
            &enable, sizeof(enable)) == OS_ENOTSUPPORTED);
        CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
            &stage, sizeof(stage)) == OS_ENOTSUPPORTED);
        CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_ETHERNET_CONFIG,
            &value, sizeof(value)) == OS_ENOTSUPPORTED && value == 42);
        CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_ETHERNET_PHY_RESET,
            &value, sizeof(value)) == OS_ENOTSUPPORTED && value == 42);
        CHECK(secondRegisters.Writes == before);
    }
    reads = secondRegisters.Reads;
    writes = secondRegisters.Writes;
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        0x100, 0, 4, &value) == OS_EINVALPARAMS);
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        3, 0, 4, &value) == OS_EINVALPARAMS);
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        0, 0, 3, &value) == OS_EINVALPARAMS);
    CHECK(DmHandleIoctl2(700, second.DeviceId, 123,
        0, 0, 4, &value) == OS_EINVALPARAMS);
    CHECK(secondRegisters.Reads == reads && secondRegisters.Writes == writes);
    second.Handler = &handler;
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_WRITE,
        0x40, 0, 4, &value) == OS_ENOTSUPPORTED);
    CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
        &control, sizeof(control)) == OS_ENOTSUPPORTED);
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_READ,
        0, 0, 4, &value) == OS_EOK);
    second.Handler = NULL;
    CHECK(DmHandleIoctl2(700, second.DeviceId, DEVICEMANAGER_IOCTL_EXT_WRITE,
        0x40, 42, 4, &value) == OS_EOK && secondRegisters.Value == 42);
    CHECK(DmHandleIoctl(700, first.DeviceId, OSIOCTLREQUEST_BUS_CONTROL,
        &control, sizeof(control)) == OS_EOK);
    CHECK(DmDeviceDestroy(first.DeviceId) == OS_EOK && first.HostBusReferences == 0);
    CHECK(second.HostBusReferences == 1);
    CHECK(DmDeviceDestroy(second.DeviceId) == OS_EOK && second.HostBusReferences == 0);
}

// Configuration space of the functions in the translated route test. Every
// function and bridge reads the same 4096 bytes, little endian.
static uint8_t      g_translatedConfig[4096];
static unsigned int g_translatedReads;

static size_t
__ReadTranslatedConfig(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t width)
{
    size_t value = 0;
    size_t i;

    (void)host; (void)bus; (void)slot; (void)function;
    CHECK(g_pciLocks == 1);
    CHECK(reg + width <= sizeof(g_translatedConfig));
    for (i = 0; i < width; i++) {
        value |= (size_t)g_translatedConfig[reg + i] << (i * 8);
    }
    g_translatedReads++;
    return value;
}

static void
__WriteTranslatedConfig(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    (void)host; (void)bus; (void)slot; (void)function; (void)reg; (void)value; (void)width;
    CHECK(0);
}

static oserr_t
__TestTranslatedDmaRoute(PciHost_t* host, struct PciDmaDescription* description)
{
    (void)host;
    CHECK(g_pciLocks == 1 && g_registryLocks == 0);
    memset(description, 0, sizeof(*description));
    description->RouteKind = DmDmaRouteKindTranslated;
    description->AddressLimit = 0xFFFFFFFFFFULL;
    description->CachePolicy = DmDmaCacheCoherent;
    return OS_EOK;
}

static unsigned int
__CountDiagnostics(const char* text)
{
    unsigned int count = 0;
    unsigned int i;

    for (i = 0; i < g_diagnosticCount; i++) {
        if (strstr(g_diagnostics[i].Text, text) != NULL) {
            count++;
        }
    }
    return count;
}

static uuid_t
__CreateTranslatedFunction(PciDevice_t* device)
{
    struct DmDeviceRegistration registration = {
        .Kind = DmDeviceDescriptionBus,
        .Bus = { .Operations = &g_pciDeviceBusOperations, .Context = device }
    };
    BusDevice_t* description;

    description = calloc(1, sizeof(*description));
    CHECK(description != NULL);
    description->Base.Length = sizeof(*description);
    registration.Description = &description->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &device->DeviceId) == OS_EOK);
    return device->DeviceId;
}

/**
 * A translated route names the function by segment and requester ID, keeps
 * the root's address limit and has no ranges. Only functions that pass the
 * bridge and ACS rules get one. The root device is refused without the check.
 */
static void
__TestPciTranslatedRoute(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadTranslatedConfig,
        .Write = __WriteTranslatedConfig,
        .GetDmaDescription = __TestTranslatedDmaRoute
    };
    PciHost_t host = {
        .Identification = { .HostId = 21, .Segment = 4, .BusEnd = 8 },
        .Operations = &operations,
        .IsExtended = 1
    };
    PciDevice_t root = { .Host = &host };
    PciDevice_t bridge = { .Host = &host, .Parent = &root, .Bus = 2, .IsBridge = 1 };
    PciDevice_t function = { .Host = &host, .Parent = &root, .Bus = 3, .Slot = 5, .Function = 6 };
    DmDmaDescription_t route;
    DmDmaDescription_t before;

    // A multifunction device with an ACS capability that reports no bits, so
    // the function passes the ACS rule.
    memset(g_translatedConfig, 0, sizeof(g_translatedConfig));
    g_translatedConfig[0x00] = 0x34;
    g_translatedConfig[0x01] = 0x12;
    g_translatedConfig[0x0E] = 0x80;
    g_translatedConfig[0x100] = PCI_EXTENDED_CAPABILITY_ID_ACS;
    g_translatedConfig[0x102] = 0x01;

    host.RootDevice = &root;
    __CreateTranslatedFunction(&root);
    __CreateTranslatedFunction(&function);

    // Requester ID: bus 3 in bits 15:8, slot 5 in bits 7:3 and function 6 in
    // bits 2:0.
    __CaptureDiagnostics();
    g_translatedReads = 0;
    memset(&route, 0xa5, sizeof(route));
    CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_EOK);
    CHECK(route.DeviceId == function.DeviceId && route.HostId == root.DeviceId);
    CHECK(route.RouteKind == DmDmaRouteKindTranslated && route.CachePolicy == DmDmaCacheCoherent);
    CHECK(route.AddressLimit == 0xFFFFFFFFFFULL && route.Map.Count == 0);
    CHECK(route.Segment == 4 && route.RequesterId == 0x032E);
    CHECK(g_translatedReads != 0 && g_diagnosticCount == 0);

    // ACS reports source validation but it is off, so the function is refused
    // with one warning from the isolation check.
    g_translatedConfig[0x104] = PCI_ACS_SOURCE_VALIDATION;
    __CaptureDiagnostics();
    before = route;
    CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&route, &before, sizeof(route)));
    CHECK(__CountDiagnostics("PciDeviceCheckIsolation") == 1);
    g_translatedConfig[0x104] = 0;

    // A conventional PCI bridge above the function may replace its requester
    // ID, so the bridge rule refuses it before ACS is read.
    function.Parent = &bridge;
    __CaptureDiagnostics();
    CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_ENOTSUPPORTED);
    CHECK(__CountDiagnostics("may replace its requester ID") == 1);
    function.Parent = &root;

    // The root device does no DMA. It is refused without the isolation check,
    // so it reads no configuration space and logs no isolation warning.
    __CaptureDiagnostics();
    g_translatedReads = 0;
    CHECK(DmDeviceDescribeDma(root.DeviceId, &route) == OS_ENOTSUPPORTED);
    CHECK(g_translatedReads == 0 && __CountDiagnostics("PciDeviceCheckIsolation") == 0);
    g_captureDiagnostics = 0;

    CHECK(DmDeviceDestroy(function.DeviceId) == OS_EOK);
    CHECK(DmDeviceDestroy(root.DeviceId) == OS_EOK);
}

// Ask for the message interrupt controller of a function, as the publish
// step does: without the PCI critical section, which the call takes itself
// for the bridge rule.
static oserr_t
__ResolveController(
    _In_ PciDevice_t* function)
{
    oserr_t status;

    CHECK(g_pciLocks == 0);
    status = PciDeviceResolveInterruptController(function);
    CHECK(g_pciLocks == 0);
    return status;
}

// Ask what a driver of the function may use, as libddk does.
static struct PciInterruptSupport
__QueryInterrupts(
    _In_ PciDevice_t* function)
{
    struct PciInterruptSupport support;

    memset(&support, 0xff, sizeof(support));
    g_msiQueryAllowed = 1;
    CHECK(__PciBusControl(function, 700, OSIOCTLREQUEST_PCI_INTERRUPT_QUERY, &support, sizeof(support)) == OS_EOK);
    g_msiQueryAllowed = 0;
    return support;
}

/**
 * A function on a host without a firmware node asks the kernel for a message
 * controller of its own, named by its segment and requester ID. When the
 * kernel answers OS_ENOTSUPPORTED it uses the controller of its host. A
 * function behind a bridge that may replace its requester ID, and a function
 * on a host with a firmware node, use the host's controller without asking.
 * Any other kernel error is passed on and changes nothing. A query reports
 * the function's controller, not the host's.
 */
static void
__TestPciInterruptController(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadTranslatedConfig,
        .Write = __WriteTranslatedConfig
    };
    static const struct FdtPciHost firmware = { .NodeOffset = 64 };
    PciNativeHeader_t header = { 0 };
    PciHost_t host = {
        .Identification = { .HostId = 22, .Segment = 4, .BusEnd = 8 },
        .Operations = &operations,
        .IsExtended = 1,
        .InterruptControllerId = 91
    };
    PciDevice_t root = { .Host = &host };
    PciDevice_t bridge = { .Host = &host, .Parent = &root, .Bus = 2, .IsBridge = 1, .Header = &header };
    PciDevice_t function = { .Host = &host, .Parent = &root, .Bus = 3, .Slot = 5, .Function = 6 };
    struct PciInterruptSupport support;
    const uuid_t own = 5000 + 0x032E;
    unsigned int queries = g_functionQueries;

    // Configuration space shared by every function here: a vendor ID, then
    // a PCI Express capability at 0x40 that names a Root Port, then an MSI
    // capability at 0x50 with one message. Bridges read only the first,
    // endpoints only the second.
    memset(g_translatedConfig, 0, sizeof(g_translatedConfig));
    g_translatedConfig[0x00] = 0x34;
    g_translatedConfig[0x01] = 0x12;
    g_translatedConfig[0x06] = PCI_STATUS_CAPABILITIES_LIST;
    g_translatedConfig[0x34] = 0x40;
    g_translatedConfig[0x40] = PCI_CAPABILITY_ID_EXPRESS;
    g_translatedConfig[0x41] = 0x50;
    g_translatedConfig[0x42] = (PCI_EXPRESS_TYPE_ROOT_PORT << PCI_EXPRESS_TYPE_SHIFT) | 2;
    g_translatedConfig[0x50] = PCI_CAPABILITY_ID_MSI;
    host.RootDevice = &root;
    __CaptureDiagnostics();

    // The kernel creates a controller for the function. Requester ID: bus 3
    // in bits 15:8, slot 5 in bits 7:3 and function 6 in bits 2:0.
    g_functionControllerStatus = OS_EOK;
    CHECK(__ResolveController(&function) == OS_EOK);
    CHECK(g_functionQueries == ++queries && function.InterruptControllerId == own);
    CHECK(g_lastFunctionQuery.FirmwareNode == 4 && g_lastFunctionQuery.RequesterId == 0x032E);
    support = __QueryInterrupts(&function);
    CHECK(support.ControllerID == own && support.Strategies == INTERRUPT_STRATEGY_MSI);

    // The kernel has no controller for it, so it uses the host's.
    g_functionControllerStatus = OS_ENOTSUPPORTED;
    CHECK(__ResolveController(&function) == OS_EOK);
    CHECK(g_functionQueries == ++queries && function.InterruptControllerId == 91);
    support = __QueryInterrupts(&function);
    CHECK(support.ControllerID == 91 && support.Strategies == INTERRUPT_STRATEGY_MSI);

    // Neither has one. The function offers no message interrupts, whatever
    // the host's ID becomes later.
    host.InterruptControllerId = UUID_INVALID;
    CHECK(__ResolveController(&function) == OS_EOK);
    CHECK(g_functionQueries == ++queries && function.InterruptControllerId == UUID_INVALID);
    host.InterruptControllerId = 91;
    support = __QueryInterrupts(&function);
    CHECK(support.ControllerID == UUID_INVALID && support.Strategies == 0);

    // Any other error is passed on and leaves the ID as it was.
    function.InterruptControllerId = 77;
    g_functionControllerStatus = OS_EOOM;
    CHECK(__ResolveController(&function) == OS_EOOM);
    g_functionControllerStatus = OS_ETIMEOUT;
    CHECK(__ResolveController(&function) == OS_ETIMEOUT);
    queries += 2;
    CHECK(g_functionQueries == queries && function.InterruptControllerId == 77);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_ERROR, "3:5.6, requester 32e"));

    // Behind a Root Port the requester ID reaches the host unchanged.
    g_functionControllerStatus = OS_EOK;
    function.Parent = &bridge;
    CHECK(__ResolveController(&function) == OS_EOK);
    CHECK(g_functionQueries == ++queries && function.InterruptControllerId == own);

    // Behind a conventional bridge (no PCI Express capability) it may not,
    // so the function does not ask and uses the host's controller. Nothing
    // is refused, so nothing is logged as a warning.
    g_translatedConfig[0x40] = 0;
    __CaptureDiagnostics();
    CHECK(__ResolveController(&function) == OS_EOK);
    CHECK(g_functionQueries == queries && function.InterruptControllerId == 91);
    CHECK(!__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "may replace its requester ID"));
    CHECK(!__HasDiagnostic(OSSYSLOGLEVEL_ERROR, "may replace its requester ID"));
    function.Parent = &root;

    // A host with a firmware node names one controller for all functions.
    host.Firmware = &firmware;
    host.InterruptControllerId = 1064;
    CHECK(__ResolveController(&function) == OS_EOK);
    CHECK(g_functionQueries == queries && function.InterruptControllerId == 1064);

    g_functionControllerStatus = OS_ENOTSUPPORTED;
    g_captureDiagnostics = 0;
    CHECK(g_pciLocks == 0);
}

#include "publication_test.inc"
// The shared RP1 fixture's older fail-on-log stub is not used by this harness.
#define OSSysLogWrite __UnusedRp1SystemDebug
#include "rp1_provider_test.inc"
#undef OSSysLogWrite
#include "dma_lease_test.inc"
#include "device_resource_test.inc"

static void __TestRemovalStopOverlap(void)
{
    struct __TestProvider busState = { 0 };
    DmDeviceRegistration_t registration = {
        .Description = __NewDescription(), .Kind = DmDeviceDescriptionGeneric,
        .Bus = { .Operations = &g_firstOperations, .Context = &busState }
    };
    CHECK(DmDeviceCreateWithBus(&registration, 0, &busState.DeviceId) == OS_EOK);
    __AssignDriver(busState.DeviceId, 700);
    g_pauseStopRequest = true;
    CHECK(DmDeviceDestroy(busState.DeviceId) == OS_EBUSY);
    CHECK(busState.References == 1 && busState.Releases == 0);
    CHECK(g_pausedStopDevice->ActiveRequests == 1 && g_pausedStopDevice->State == DmDeviceRemoving);
    g_pauseStopRequest = false;
    DmDeviceRequestRelease(g_pausedStopDevice);
    CHECK(DmDeviceDestroy(busState.DeviceId) == OS_EOK && busState.Releases == 1);
    g_pausedStopDevice = NULL;
}

int
main(void)
{
    DmDevicesInitialize();
    __TestRemovalStopOverlap();
    __TestProviders();
    __TestRegistrationFailures();
    __TestDescriptionsWithoutProviders();
    __TestPciProvider();
    __TestPciTranslatedRoute();
    __TestPciInterruptController();
    __TestPublicationFailures();
    __TestPublicationCopies();
    __TestPublicationLifecycle();
    __TestRp1Providers();
    __TestDmaDescriptions();
    __TestDmaLeases();
    __TestRp1DmaLease();
    __TestRp1ResourcePath();
    CHECK(g_devices.count == 0 && g_registryLocks == 0 && g_pciLocks == 0);
    CHECK(g_rp1LockDepth == 0);
    puts("Device providers: dispatch, ownership, removal during requests, description kinds, PCI access and translated PCI routes passed");
    return 0;
}

// Ethernet hardware and firmware behavior is covered by ethernet_test.c.
// These registry fixtures have neither a firmware tree nor GEM hardware.
// Firmware node answers are covered by ethernet_test.c for the same reason.
oserr_t FdtNodeDescriptionRead(const struct FdtTree* tree, uint32_t node, uint32_t offset,
    uint8_t* buffer, uint32_t capacity, uint32_t* length, uint32_t* count)
{
    (void)tree; (void)node; (void)offset; (void)buffer; (void)capacity; (void)length; (void)count;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}
oserr_t FdtEthernetConfiguration(const struct FdtTree* tree, uint32_t node,
    struct DeviceEthernetConfiguration* config)
{
    (void)tree; (void)node; (void)config;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}
// GEM and UART preparation are covered by ethernet_test.c and
// rp1_serial_test.c. These registry fixtures have neither child, so their
// children have no dependency plan and never pulse a PHY reset line.
oserr_t DmPhyResetPulse(struct DmDependencyConsumer* consumer, const struct DeviceEthernetReset* reset)
{ (void)consumer; (void)reset; CHECK(0); return OS_ENOTSUPPORTED; }
void DmPhyResetRelease(struct DmDependencyConsumer* consumer) { CHECK(consumer->PhyReset.State == DmPhyResetIdle); }
int DmPhyResetHasFailed(const struct DmDependencyConsumer* consumer)
{ CHECK(consumer->PhyReset.State == DmPhyResetIdle); return 0; }
int DmPhyResetWaits(const struct DmDependencyConsumer* consumer, enum DmWaitingLog log)
{ (void)consumer; (void)log; CHECK(0); return 0; }
int Rp1SerialIsDevice(const struct Rp1Child* child)
{
    (void)child;
    return 0;
}
oserr_t Rp1SerialCheckPrepare(const struct Rp1Child* child)
{
    (void)child;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// The controllers of RP1 children and the children that wait for them are
// covered by rp1_serial_test.c. No child of these fixtures has a plan, so
// none waits, and none works as a controller.
oserr_t DmControllerControl(struct DmDependencyConsumer* consumer, uuid_t deviceId, uuid_t principal,
    enum OSIOCtlRequest request, void* buffer, size_t length)
{ (void)consumer; (void)deviceId; (void)principal; (void)request; (void)buffer; (void)length; CHECK(0); return OS_ENOTSUPPORTED; }
void DmControllerEnd(struct DmDependencyConsumer* consumer) { CHECK(consumer->Controller == NULL); }
void DmControllerCollect(void) { }
int DmControllerInUse(const struct DmDependencyConsumer* consumer) { CHECK(consumer->Controller == NULL); return 0; }
void DmWaitingRegisterBus(struct DmWaitingBusListener* listener, DmWaitingBusReleaseFn release, void* context)
{ (void)listener; (void)release; (void)context; }
void DmWaitingUnregisterBus(struct DmWaitingBusListener* listener)
{ (void)listener; }
void DmWaitingNotifyOtherBuses(void* excludeContext)
{ (void)excludeContext; }
int Rp1WaitingCheck(struct Rp1Child* child, enum DmWaitingLog log)
{ (void)log; CHECK(child->Consumer.PlanCount == 0); return 0; }
void Rp1WaitingRelease(struct Rp1Bus* bus) { (void)bus; CHECK(0); }
void Rp1WaitingReleaseCallback(void* context) { (void)context; CHECK(0); }

// No child of these fixtures has a dependency plan, so nothing is decoded.
void FdtDecodeQuietBegin(void) { }
void FdtDecodeQuietEnd(void) { }
oserr_t FdtPlatformDependencies(const struct FdtTree* tree, uint32_t node, struct FdtPlatformDependencies* dependencies)
{ (void)tree; (void)node; (void)dependencies; CHECK(0); return OS_ENOTSUPPORTED; }
oserr_t FdtPlatformLocalDependencies(const struct FdtTree* tree, uint32_t node, struct FdtPlatformDependencies* dependencies)
{ (void)tree; (void)node; (void)dependencies; CHECK(0); return OS_ENOTSUPPORTED; }
const struct FdtResources* FdtTreeNode(const struct FdtTree* tree, uint32_t offset)
{ (void)tree; (void)offset; CHECK(0); return NULL; }
oserr_t FdtFixedClockRate(const struct FdtNode* node, uint32_t* rate)
{ (void)node; (void)rate; CHECK(0); return OS_ENOTSUPPORTED; }

// These older fixtures create no manager attachments. Catch unexpected kernel
// registration instead of pretending a real attachment was installed.
oserr_t DMAAttachmentRegister(uuid_t manager, const OSDmaAttachmentParameters_t* parameters, OSDmaAttachmentId_t* output)
{ (void)manager; (void)parameters; (void)output; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMAAttachmentRemove(uuid_t manager, const OSDmaAttachmentId_t* id)
{ (void)manager; (void)id; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMADomainCreate(uuid_t manager, const OSDmaDomainParameters_t* parameters, OSDmaDomainId_t* domainOut)
{ (void)manager; (void)parameters; (void)domainOut; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMADomainDestroy(uuid_t manager, const OSDmaDomainId_t* domain)
{ (void)manager; (void)domain; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMAAttachmentRegisterTranslated(uuid_t manager, const OSDmaTranslatedAttachmentParameters_t* parameters,
                                        OSDmaAttachmentId_t* attachmentOut)
{ (void)manager; (void)parameters; (void)attachmentOut; CHECK(0); return OS_EUNKNOWN; }

oserr_t DmDmaDrainEventsLocked(void)
{ CHECK(g_dmDmaState.Devices == NULL); return OS_EOK; }

oserr_t DMAAttachmentBind(uuid_t manager, const OSDmaBindParameters_t* request, OSDmaBindingResult_t* result)
{ (void)manager; (void)request; (void)result; CHECK(0); return OS_ENOTSUPPORTED; }
