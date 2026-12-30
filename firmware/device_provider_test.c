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
static oserr_t      g_failPublicationDmaStatus = OS_EOOM;
static oserr_t __TestPublicationDma(uuid_t device)
{
    (void)device;
    g_publicationDmaCalls++;
    return g_publicationDmaCalls == g_failPublicationDmaAt ? g_failPublicationDmaStatus : OS_EOK;
}
#define DmDmaRegisterDevice __TestPublicationDma
#ifndef PUBLICATION_SOURCE
#define PUBLICATION_SOURCE "../../services/deviced/core/publication.c"
#endif
#include PUBLICATION_SOURCE
#undef DmDmaRegisterDevice
#undef DmDeviceEnableDriverBinding
#undef calloc
#ifndef PCI_DEVICE_SOURCE
#define PCI_DEVICE_SOURCE "../../services/deviced/bus/pci/device.c"
#endif
#include PCI_DEVICE_SOURCE
#include "pci_acpi_node_fake.inc"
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

// Counts the event reads of the DMA service. __TestRequestDmaLock checks that
// a request that does not turn DMA on reads no events.
static unsigned int g_drainCalls;
// Set while __TestRequestDmaLock has installed a DMA binding by hand. The
// kernel binding check then answers with g_bindingCheckResult.
static int g_bindingChecksAllowed;
static OSDmaBindParameters_t g_bindingCheckRequest;
static OSDmaBindingResult_t g_bindingCheckResult;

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

// The MSI-X engine as the cleanup after a lost driver reaches it
// (__TestPciDriverLost). Only that case lets a request reach it. It records
// each operation, its allocation and the command register at that time, and
// answers with Answers in order. A released reservation restores the command
// bits it saved, as __MsixRestoreConfiguration does, and is freed.
static struct {
    int          Allowed;
    unsigned int Calls;
    uint32_t     Operations[4];
    uuid_t       Allocations[4];
    uint16_t     Commands[4];
    oserr_t      Answers[4];
} g_lostMsix;
static uint8_t g_lostConfig[256];

oserr_t
PciMsixDeviceControl(
    _In_ struct PciDevice* device,
    _In_ const struct PciInterruptRequest* request)
{
    uint16_t* command = (uint16_t*)&g_lostConfig[PCI_COMMAND_OFFSET];
    oserr_t   status;

    CHECK(g_lostMsix.Allowed && g_lostMsix.Calls < 4 && g_pciLocks == 1);
    CHECK(request->Strategy == INTERRUPT_STRATEGY_MSIX && request->Count == 0 && request->Reserved == 0);
    g_lostMsix.Operations[g_lostMsix.Calls] = request->Operation;
    g_lostMsix.Allocations[g_lostMsix.Calls] = request->Allocation;
    g_lostMsix.Commands[g_lostMsix.Calls] = *command;
    status = g_lostMsix.Answers[g_lostMsix.Calls++];
    // Like the real engine, a second release finds nothing left to restore.
    if (status == OS_EOK && request->Operation == PciInterruptRelease && device->Msix != NULL) {
        *command = (uint16_t)((*command & ~MSIX_COMMAND_BITS) | (device->Msix->Command & MSIX_COMMAND_BITS));
        free(device->Msix);
        device->Msix = NULL;
    }
    return status;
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

// The request gate of the RP1 bus. No case here sends two requests for one
// child at once, so no request ever waits. A wait would never end.
void usched_cnd_init(struct usched_cnd* condition) { memset(condition, 0, sizeof(*condition)); }
void usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    (void)condition; (void)mutex;
    CHECK(0);
}
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; CHECK(g_rp1LockDepth != 0); }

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
    // A request that the device manager does not answer itself reaches the
    // assigned device's bus callback, whose status is returned unchanged:
    // one with and one without __IOCTL_IN.
    CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE,
        &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(second.Controls == 20);
    CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_DEVICE_RESET,
        &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(second.Controls == 30);
    CHECK(DmHandleIoctl(701, second.DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE,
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

// Bus callbacks of __TestRequestDmaLock. Each records whether the DMA lock was
// held while it ran.
static int          g_callbackSawDmaLock;
static unsigned int g_lockProbeControls;
static unsigned int g_lockProbeRegisters;

static oserr_t
__LockProbeControl(
    _In_ void* context,
    _In_ uuid_t principal,
    _In_ enum OSIOCtlRequest request,
    _In_ void* buffer,
    _In_ size_t length)
{
    (void)context; (void)request; (void)buffer; (void)length;
    CHECK(g_registryLocks == 0 && principal == 700);
    g_callbackSawDmaLock = g_dmDmaLock.references;
    g_lockProbeControls++;
    return OS_EOK;
}

static oserr_t
__LockProbeAccessRegister(
    _In_ void* context,
    _In_ int direction,
    _In_ unsigned int reg,
    _InOut_ size_t* value,
    _In_ size_t width)
{
    (void)context; (void)direction; (void)reg; (void)value; (void)width;
    CHECK(g_registryLocks == 0);
    g_callbackSawDmaLock = g_dmDmaLock.references;
    g_lockProbeRegisters++;
    return OS_EOK;
}

static const struct DmDeviceBusOperations g_lockProbeOperations = {
    .AddReference = __ProviderRetain,
    .Release = __ProviderRelease,
    .Control = __LockProbeControl,
    .AccessRegister = __LockProbeAccessRegister
};

// Only a request that turns DMA on (bus mastering or the DeviceStart stage)
// runs under the DMA lock. Every other request, and every register access,
// reaches the bus with the DMA lock free and reads no DMA events. Both kinds
// still refuse a caller that is not the driver, and a device in removal. The
// DMA binding of the device is set up by hand: the kernel side of it is
// covered by dma_service_test.
static void
__TestRequestDmaLock(void)
{
    static struct DmDmaLease lease;
    struct __TestProvider provider = { 0 };
    struct DmDeviceRegistration registration = {
        .Description = __NewDescription(),
        .Kind = DmDeviceDescriptionGeneric,
        .Bus = { .Operations = &g_lockProbeOperations, .Context = &provider }
    };
    struct OSIOCtlBusControl noMaster = { .Flags = DEVICEMANAGER_IOCTL_ENABLE | DEVICEMANAGER_IOCTL_MMIO_ENABLE };
    struct OSIOCtlBusControl master = { .Flags = DEVICEMANAGER_IOCTL_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE };
    enum DeviceStage prepare = DevicePrepare;
    enum DeviceStage start = DeviceStart;
    enum DeviceStage stop = DeviceStop;
    enum DmDmaManagerState managerState = g_dmDmaState.ManagerState;
    DmDmaHost_t host = { 0 };
    DmDmaAttachment_t attachment = { 0 };
    uuid_t id;
    size_t value = 0;
    unsigned int drains;

    CHECK(DmDeviceCreateWithBus(&registration, 0, &provider.DeviceId) == OS_EOK);
    id = provider.DeviceId;
    __AssignDriver(id, 700);

    // Requests that do not turn DMA on.
    drains = g_drainCalls;
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &noMaster, sizeof(noMaster)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 0);
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &prepare, sizeof(prepare)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 0);
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stop, sizeof(stop)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 0);
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_RESOURCES, &value, sizeof(value)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 0);
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl2(700, id, DEVICEMANAGER_IOCTL_EXT_READ, 0x40, 0, 4, &value) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 0 && g_lockProbeRegisters == 1);
    CHECK(g_lockProbeControls == 4 && g_drainCalls == drains);

    // Without a DMA manager, a request that turns DMA on is refused before
    // it reaches the bus.
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &master, sizeof(master)) == OS_ENOTSUPPORTED);
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &start, sizeof(start)) == OS_ENOTSUPPORTED);
    CHECK(g_lockProbeControls == 4 && g_drainCalls == drains + 2 && g_dmDmaLock.references == 0);

    // A live binding on a ready host: both requests that turn DMA on reach
    // the bus with the DMA lock held.
    host.Device = id;
    host.Devices = 1;
    host.State = DmDmaHostReady;
    attachment.Device = id;
    attachment.RouteState = DmDmaRouteReady;
    attachment.Id.Value = 41;
    attachment.Host = &host;
    attachment.Binding.Principal = 700;
    attachment.Binding.RequestId = 1;
    attachment.Binding.Lease = &lease;
    attachment.Binding.Result = (OSDmaBindingResult_t) { .Handle = 77, .Generation = 3 };
    g_dmDmaState.ManagerState = DmDmaManagerReady;
    g_dmDmaState.Devices = &attachment;
    g_dmDmaState.Hosts = &host;
    g_bindingChecksAllowed = 1;
    g_bindingCheckRequest = (OSDmaBindParameters_t) { .Attachment = 41, .Principal = 700, .RequestId = 1 };
    g_bindingCheckResult = attachment.Binding.Result;
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &master, sizeof(master)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 1);
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &start, sizeof(start)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 1);
    CHECK(g_lockProbeControls == 6 && g_dmDmaLock.references == 0);
    // A request that does not turn DMA on still runs without the lock.
    g_callbackSawDmaLock = -1;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stop, sizeof(stop)) == OS_EOK);
    CHECK(g_callbackSawDmaLock == 0 && g_lockProbeControls == 7);

    // Another caller is refused on both paths before the bus sees the request,
    // also one whose low 32 bits match the driver.
    CHECK(DmHandleIoctl(701, id, OSIOCTLREQUEST_BUS_CONTROL, &noMaster, sizeof(noMaster)) == OS_EPERMISSIONS);
    CHECK(DmHandleIoctl(701, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stop, sizeof(stop)) == OS_EPERMISSIONS);
    CHECK(DmHandleIoctl((1ULL << 32) | 700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stop, sizeof(stop)) == OS_EPERMISSIONS);
    CHECK(DmHandleIoctl(701, id, OSIOCTLREQUEST_BUS_CONTROL, &master, sizeof(master)) == OS_EPERMISSIONS);
    CHECK(DmHandleIoctl(701, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &start, sizeof(start)) == OS_EPERMISSIONS);
    CHECK(DmHandleIoctl2(701, id, DEVICEMANAGER_IOCTL_EXT_READ, 0x40, 0, 4, &value) == OS_EPERMISSIONS);
    CHECK(g_lockProbeControls == 7 && g_lockProbeRegisters == 1);

    // A device in removal is refused on both paths.
    DmDeviceFindLocked(id)->State = DmDeviceRemoving;
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &noMaster, sizeof(noMaster)) == OS_EBUSY);
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stop, sizeof(stop)) == OS_EBUSY);
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &master, sizeof(master)) == OS_EBUSY);
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_DEVICE_SET_STAGE, &start, sizeof(start)) == OS_EBUSY);
    CHECK(DmHandleIoctl2(700, id, DEVICEMANAGER_IOCTL_EXT_READ, 0x40, 0, 4, &value) == OS_EBUSY);
    CHECK(g_lockProbeControls == 7 && g_lockProbeRegisters == 1 && g_dmDmaLock.references == 0);

    g_bindingChecksAllowed = 0;
    g_dmDmaState.Devices = NULL;
    g_dmDmaState.Hosts = NULL;
    g_dmDmaState.ManagerState = managerState;
    CHECK(DmDeviceDestroy(id) == OS_EOK && provider.References == 0);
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
    CHECK(DmDeviceCreate(child, 0, 0, &childId) == OS_EOK);
    CHECK(DmDeviceDestroy(parentId) == OS_EBUSY);
    CHECK(provider.References == 1);
    rejected = __NewDescription();
    rejected->ParentId = parentId;
    CHECK(DmDeviceCreate(rejected, 0, 0, &id) == OS_ENOENT && id == UUID_INVALID);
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
    bus->Base.Kind = DeviceDescriptionBus;
    bus->Base.Length = sizeof(*bus);
    bus->Type = BusTypePci;
    CHECK(DmDeviceCreate(&bus->Base, 0, 0, &id) == OS_EOK);
    CHECK(DmDeviceFindLocked(id)->Kind == DmDeviceDescriptionBus);
    __AssignDriver(id, 700);
    CHECK(DmHandleIoctl(700, id, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control)) == OS_ENOTSUPPORTED);
    CHECK(DmHandleIoctl2(700, id, 0, 0, 0, 4, &value) == OS_ENOTSUPPORTED);
    DmDeviceFindLocked(id)->DriverId = 17;
    CHECK(DmDeviceDestroy(id) == OS_EOK);
    usb->Base.Kind = DeviceDescriptionUsb;
    usb->Base.Length = sizeof(*usb);
    CHECK(DmDeviceCreate(&usb->Base, 0, 0, &id) == OS_EOK);
    CHECK(DmDeviceFindLocked(id)->Kind == DmDeviceDescriptionUsb);
    CHECK(DmDeviceDestroy(id) == OS_EOK);
    platform->Base.Kind = DeviceDescriptionPlatform;
    platform->Base.Length = sizeof(*platform);
    CHECK(DmDeviceCreate(&platform->Base, 0, 0, &id) == OS_EINVALPARAMS);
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
    description->Base.Kind = DeviceDescriptionBus;
    description->Base.Length = sizeof(*description);
    description->Segment = 99;
    registration.Description = &description->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &first.DeviceId) == OS_EOK);
    __AssignDriver(first.DeviceId, 700);
    description = calloc(1, sizeof(*description));
    CHECK(description != NULL);
    description->Base.Kind = DeviceDescriptionBus;
    description->Base.Length = sizeof(*description);
    registration.Description = &description->Base;
    registration.Bus.Context = &second;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &second.DeviceId) == OS_EOK);
    __AssignDriver(second.DeviceId, 700);
    CHECK(first.HostBusReferences == 1 && second.HostBusReferences == 1);
    firstHost.RootDevice = &root;

    // Route queries read the host's configured translation without touching
    // device registers. Active preparation must return the same description.
    // The function is the DMA host of its own route, so it is a recovery
    // group of its own (__PciStopDma).
    CHECK(DmDeviceDescribeDma(first.DeviceId, &route) == OS_EOK);
    CHECK(route.DeviceId == first.DeviceId && route.HostId == first.DeviceId && route.HostId != root.DeviceId);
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
        CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE,
            &value, sizeof(value)) == OS_ENOTSUPPORTED && value == 42);
        CHECK(DmHandleIoctl(700, second.DeviceId, OSIOCTLREQUEST_DEVICE_RESET,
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
    description->Base.Kind = DeviceDescriptionBus;
    description->Base.Length = sizeof(*description);
    registration.Description = &description->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &device->DeviceId) == OS_EOK);
    return device->DeviceId;
}

/*
 * The cleanup after a driver whose process ended (__PciDriverLost in
 * bus/pci/device.c). The function's configuration space is g_lostConfig.
 */

static size_t
__ReadLostConfig(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t width)
{
    size_t value = 0;

    (void)host; (void)bus; (void)slot; (void)function;
    CHECK(g_pciLocks == 1 && g_registryLocks == 0);
    CHECK(reg + width <= sizeof(g_lostConfig));
    for (size_t i = 0; i < width; i++) {
        value |= (size_t)g_lostConfig[reg + i] << (i * 8);
    }
    return value;
}

static void
__WriteLostConfig(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    (void)host; (void)bus; (void)slot; (void)function;
    CHECK(g_pciLocks == 1 && g_registryLocks == 0);
    CHECK(reg + width <= sizeof(g_lostConfig));
    for (size_t i = 0; i < width; i++) {
        g_lostConfig[reg + i] = (uint8_t)(value >> (i * 8));
    }
}

// The command register of the function.
static uint16_t
__LostCommand(void)
{
    return (uint16_t)(g_lostConfig[PCI_COMMAND_OFFSET] | (g_lostConfig[PCI_COMMAND_OFFSET + 1] << 8));
}

// The function as its driver left it: bus mastering, memory and I/O decoding
// on, and an enabled 32-bit MSI capability at 0x50 whose saved registers are
// all zero.
static void
__LostSetUp(
    _Out_ PciDevice_t* function,
    _In_  PciHost_t*   host)
{
    memset(g_lostConfig, 0, sizeof(g_lostConfig));
    g_lostConfig[PCI_COMMAND_OFFSET] = PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO;
    g_lostConfig[0x52] = 0x01;
    g_lostConfig[0x54] = 0xF0;
    g_lostConfig[0x58] = 0x41;
    memset(function, 0, sizeof(*function));
    function->Host = host;
    function->Bus = 1;
    function->Slot = 2;
    function->Msi = (struct PciMsiState) {
        .Allocation = 77, .Stage = PciMsiMayDeliver, .Capability = 0x50
    };
    memset(&g_lostMsix, 0, sizeof(g_lostMsix));
}

// Runs DriverLost as the device manager does: through the operations of the
// bus, with no lock held before and none left held after.
static void
__LostRun(
    _In_ PciDevice_t* function)
{
    CHECK(g_pciDeviceBusOperations.DriverLost != NULL);
    CHECK(g_pciLocks == 0 && g_registryLocks == 0);
    g_pciDeviceBusOperations.DriverLost(function);
    CHECK(g_pciLocks == 0 && g_registryLocks == 0);
}

/**
 * The function stops writing memory and sending message interrupts: bus
 * mastering and decoding go off, and the MSI or MSI-X reservation of the
 * ended driver is disabled and released with its own allocation, so a later
 * driver may write configuration space again. Nothing asks the kernel: the
 * allocation went with the driver's process. A failed step is logged and the
 * next one still runs.
 */
static void
__TestPciDriverLost(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadLostConfig,
        .Write = __WriteLostConfig
    };
    static const struct PciFunctionHandler locked = { .LockPciSettings = 1 };
    PciHost_t   host = { .Identification = { .HostId = 31, .BusEnd = 8 }, .Operations = &operations };
    PciDevice_t function;
    size_t      value = 0x12345678;

    // MSI: stopped, then its saved registers come back, and INTx stays off.
    __LostSetUp(&function, &host);
    CHECK(__PciIoctlDevice(&function, DEVICEMANAGER_IOCTL_EXT_WRITE, 0x40, &value, 4) == OS_EBUSY);
    __CaptureDiagnostics();
    __LostRun(&function);
    CHECK(__LostCommand() == PCI_COMMAND_INTDISABLE);
    CHECK(function.Msi.Stage == PciMsiUnused && g_lostConfig[0x52] == 0);
    CHECK(g_lostConfig[0x54] == 0 && g_lostConfig[0x58] == 0);
    CHECK(g_diagnosticCount == 0);
    g_captureDiagnostics = 0;
    g_pciLocks++;
    CHECK(__PciIoctlDevice(&function, DEVICEMANAGER_IOCTL_EXT_WRITE, 0x40, &value, 4) == OS_EOK);
    g_pciLocks--;

    // MSI-X: bus mastering is off before the table is touched, and memory
    // decoding stays on for the table until the release restores the
    // command bits that bus control asked for last.
    __LostSetUp(&function, &host);
    function.Msi.Stage = PciMsiUnused;
    g_lostConfig[0x52] = 0;
    function.Msix = calloc(1, sizeof(struct PciMsixState));
    CHECK(function.Msix != NULL);
    function.Msix->Allocation = 66;
    g_lostMsix.Allowed = 1;
    __LostRun(&function);
    CHECK(g_lostMsix.Calls == 2 && function.Msix == NULL);
    CHECK(g_lostMsix.Operations[0] == PciInterruptDisable && g_lostMsix.Operations[1] == PciInterruptRelease);
    CHECK(g_lostMsix.Allocations[0] == 66 && g_lostMsix.Allocations[1] == 66);
    CHECK(!(g_lostMsix.Commands[0] & PCI_COMMAND_BUSMASTER) && (g_lostMsix.Commands[0] & PCI_COMMAND_MMIO));
    CHECK(__LostCommand() == PCI_COMMAND_INTDISABLE);

    // A failed step is logged, and the next one still runs. The settings of
    // a function whose handler locks them stay, the MSI-X reservation that
    // refuses its disable stays, and the MSI reservation is released anyway.
    __LostSetUp(&function, &host);
    function.Handler = &locked;
    function.Msix = calloc(1, sizeof(struct PciMsixState));
    CHECK(function.Msix != NULL);
    function.Msix->Allocation = 66;
    g_lostMsix.Allowed = 1;
    g_lostMsix.Answers[0] = OS_EBUSY;
    __CaptureDiagnostics();
    __LostRun(&function);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_ERROR, "stay as the driver left them"));
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_ERROR, "MSI-X allocation 66"));
    CHECK(g_lostMsix.Calls == 1 && function.Msix != NULL && function.Msix->Allocation == 66);
    CHECK(function.Msi.Stage == PciMsiUnused && g_lostConfig[0x52] == 0);
    CHECK(__LostCommand() & PCI_COMMAND_BUSMASTER);
    g_captureDiagnostics = 0;
    free(function.Msix);
    g_lostMsix.Allowed = 0;
    printf("PCI cleanup after a lost driver: passed\n");
}

/*
 * What the PCI bus does for the ACPI node of a function (bus/pci/acpi-node.h). The calls
 * are counted by pci_acpi_node_fake.inc.
 */

// The command register that each call must find, and no lock may be held. The driver's
// end comes before the bus is touched, a prepare after memory decoding is on.
static void
__CheckNodeCall(
    _In_ enum __NodeCall call,
    _In_ PciDevice_t*    function)
{
    CHECK(function != NULL && g_pciLocks == 0 && g_registryLocks == 0);
    if (call == __NodeCallPrepare) {
        CHECK(__LostCommand() & PCI_COMMAND_MMIO);
    } else if (call == __NodeCallStop || call == __NodeCallDriverLost) {
        CHECK(__LostCommand() & PCI_COMMAND_BUSMASTER);
    }
}

static oserr_t
__SetNodeStage(
    _In_ PciDevice_t*     function,
    _In_ enum DeviceStage stage)
{
    return g_pciDeviceBusOperations.Control(function, 900, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
}

/**
 * The stage of a function reaches its node: a stop is asked for before the hardware
 * changes, and a prepare is told only when it worked. The controller and evaluation
 * requests go to the node with everything the driver sent, outside the PCI critical
 * section. The end of a driver ends the controller before the bus mastering goes off.
 */
static void
__TestPciAcpiNode(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadLostConfig,
        .Write = __WriteLostConfig
    };
    static const struct PciFunctionHandler locked = { .LockPciSettings = 1 };
    static const enum OSIOCtlRequest       requests[] = {
        OSIOCTLREQUEST_CONTROLLER_ENABLE, OSIOCTLREQUEST_CONTROLLER_DISABLE
    };
    PciHost_t   host = { .Identification = { .HostId = 31, .BusEnd = 8 }, .Operations = &operations };
    PciDevice_t function;
    uint8_t     buffer[4];

    memset(&g_nodeFake, 0, sizeof(g_nodeFake));
    g_nodeFake.Check = __CheckNodeCall;

    // A refused stop leaves the function as it is.
    __LostSetUp(&function, &host);
    g_nodeFake.Status[__NodeCallStop] = OS_EBUSY;
    CHECK(__SetNodeStage(&function, DeviceStop) == OS_EBUSY);
    CHECK(__LostCommand() == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO));
    g_nodeFake.Status[__NodeCallStop] = OS_EOK;
    CHECK(__SetNodeStage(&function, DeviceStop) == OS_EOK);
    CHECK(!(__LostCommand() & PCI_COMMAND_BUSMASTER));
    CHECK(g_nodeFake.Calls[__NodeCallStop] == 2 && g_nodeFake.Calls[__NodeCallPrepare] == 0);

    // A prepare that the bus refuses is no prepare.
    memset(g_lostConfig, 0, sizeof(g_lostConfig));
    function.Handler = &locked;
    CHECK(__SetNodeStage(&function, DevicePrepare) == OS_ENOTSUPPORTED);
    CHECK(g_nodeFake.Calls[__NodeCallPrepare] == 0);
    function.Handler = NULL;
    CHECK(__SetNodeStage(&function, DevicePrepare) == OS_EOK && g_nodeFake.Calls[__NodeCallPrepare] == 1);
    CHECK(__SetNodeStage(&function, DeviceStart) == OS_EOK && g_nodeFake.Calls[__NodeCallPrepare] == 2);
    CHECK(g_nodeFake.Calls[__NodeCallStop] == 2);

    // The requests, with the answer of the node.
    g_nodeFake.Status[__NodeCallController] = OS_EEXISTS;
    for (unsigned int i = 0; i < 2; i++) {
        CHECK(g_pciDeviceBusOperations.Control(&function, 900 + i, requests[i], &buffer[0], 3 + i) == OS_EEXISTS);
        CHECK(g_nodeFake.Calls[__NodeCallController] == i + 1 && g_nodeFake.Request == requests[i]);
        CHECK(g_nodeFake.Principal == 900 + i && g_nodeFake.Buffer == &buffer[0] && g_nodeFake.Length == 3 + i);
    }
    g_nodeFake.Buffer = NULL;
    g_nodeFake.Status[__NodeCallEvaluate] = OS_ENOENT;
    CHECK(g_pciDeviceBusOperations.Control(&function, 900, OSIOCTLREQUEST_ACPI_EVALUATE, &buffer[0], 2) == OS_ENOENT);
    CHECK(g_nodeFake.Calls[__NodeCallEvaluate] == 1 && g_nodeFake.Buffer == &buffer[0] && g_nodeFake.Length == 2);

    // The end of the driver.
    __LostSetUp(&function, &host);
    __LostRun(&function);
    CHECK(g_nodeFake.Calls[__NodeCallDriverLost] == 1 && !(__LostCommand() & PCI_COMMAND_BUSMASTER));
    memset(&g_nodeFake, 0, sizeof(g_nodeFake));
    printf("PCI requests and cleanup for an ACPI node: passed\n");
}

/*
 * The DMA stop of a PCI function (__PciStopDma in bus/pci/device.c), which DMA
 * recovery runs when a driver of the function ended with DMA open. The
 * function's configuration space is g_lostConfig.
 */

// A register write that the function ignores, so its command register keeps
// the bus master bit.
static void
__IgnoreConfigWrite(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    (void)host; (void)bus; (void)slot; (void)function; (void)reg; (void)value; (void)width;
    CHECK(g_pciLocks == 1 && g_registryLocks == 0);
}

static void
__SetLostCommand(
    _In_ uint16_t command)
{
    g_lostConfig[PCI_COMMAND_OFFSET] = (uint8_t)command;
    g_lostConfig[PCI_COMMAND_OFFSET + 1] = (uint8_t)(command >> 8);
}

/**
 * Every function of a PCI host is the DMA host of its own route, so each is a
 * recovery group of its own. Its stop turns its bus mastering off, keeps the
 * other command bits, and reads the register back: OS_EOK only when the bit
 * reads clear. The host root, a bridge and a function that deviced serves
 * itself (a function handler, as the RP1 has) refuse the stop with
 * OS_ENOTSUPPORTED and touch no register.
 */
static void
__TestPciStopDma(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadLostConfig,
        .Write = __WriteLostConfig,
        .GetDmaDescription = __TestPciDmaRoute
    };
    static const struct PciHostOperations stuck = {
        .Read = __ReadLostConfig,
        .Write = __IgnoreConfigWrite
    };
    static const struct PciFunctionHandler handler = { .LockPciSettings = 1 };
    const uint16_t     running = PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO |
                                 PCI_COMMAND_INTDISABLE;
    PciHost_t          host = { .Identification = { .HostId = 32, .Segment = 3, .BusEnd = 8 }, .Operations = &operations };
    PciDevice_t        root = { .Host = &host };
    PciDevice_t        bridge = { .Host = &host, .Parent = &root, .Bus = 1, .IsBridge = 1 };
    PciDevice_t        first = { .Host = &host, .Parent = &root, .Bus = 2 };
    PciDevice_t        second = { .Host = &host, .Parent = &root, .Bus = 2, .Function = 1 };
    PciDevice_t        unregistered = { .Host = &host, .Parent = &root, .Bus = 2, .Function = 2 };
    DmDmaDescription_t route;

    host.RootDevice = &root;
    __CreateTranslatedFunction(&root);
    __CreateTranslatedFunction(&first);
    __CreateTranslatedFunction(&second);

    // Two functions of one host name two different DMA hosts, themselves.
    CHECK(DmDeviceDescribeDma(first.DeviceId, &route) == OS_EOK && route.HostId == first.DeviceId);
    CHECK(DmDeviceDescribeDma(second.DeviceId, &route) == OS_EOK && route.HostId == second.DeviceId);
    CHECK(first.DeviceId != second.DeviceId && route.HostId != root.DeviceId);
    // A function without a registry ID has no DMA host yet.
    CHECK(g_pciDeviceBusOperations.DescribeDma(&unregistered, &route) == OS_EBUSY);

    // The stop goes through the bus operations, as DMA recovery calls it.
    memset(g_lostConfig, 0, sizeof(g_lostConfig));
    __SetLostCommand(running);
    __CaptureDiagnostics();
    CHECK(DmDeviceStopDma(first.DeviceId) == OS_EOK);
    CHECK(__LostCommand() == (running & ~PCI_COMMAND_BUSMASTER));
    CHECK(g_diagnosticCount == 0 && g_pciLocks == 0);
    // A function that is stopped already is stopped again.
    CHECK(DmDeviceStopDma(first.DeviceId) == OS_EOK);
    CHECK(__LostCommand() == (running & ~PCI_COMMAND_BUSMASTER));

    // A register that keeps the bit is a failed stop, with one error.
    host.Operations = &stuck;
    __SetLostCommand(running);
    CHECK(DmDeviceStopDma(first.DeviceId) == OS_EDEVFAULT);
    CHECK(__LostCommand() == running && g_pciLocks == 0);
    CHECK(__CountDiagnostics("bus mastering of 3:2:0.0 is still on") == 1);
    host.Operations = &operations;

    // A function that answers all ones is not written.
    __CaptureDiagnostics();
    __SetLostCommand(0xFFFF);
    CHECK(DmDeviceStopDma(first.DeviceId) == OS_EDEVFAULT);
    CHECK(__LostCommand() == 0xFFFF && g_pciLocks == 0);
    CHECK(__CountDiagnostics("command register of 3:2:0.0 could not be read") == 1);

    // The root, a bridge and a function that deviced serves itself refuse.
    __SetLostCommand(running);
    __CaptureDiagnostics();
    CHECK(DmDeviceStopDma(root.DeviceId) == OS_ENOTSUPPORTED);
    CHECK(g_pciDeviceBusOperations.StopDma(&bridge) == OS_ENOTSUPPORTED);
    second.Handler = &handler;
    CHECK(DmDeviceStopDma(second.DeviceId) == OS_ENOTSUPPORTED);
    second.Handler = NULL;
    CHECK(__LostCommand() == running && g_pciLocks == 0);
    CHECK(__CountDiagnostics("cannot be stopped by turning its bus mastering off") == 3);
    g_captureDiagnostics = 0;

    CHECK(DmDeviceDestroy(second.DeviceId) == OS_EOK);
    CHECK(DmDeviceDestroy(first.DeviceId) == OS_EOK);
    CHECK(DmDeviceDestroy(root.DeviceId) == OS_EOK);
    printf("PCI DMA stop of one function: passed\n");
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
    CHECK(route.DeviceId == function.DeviceId && route.HostId == function.DeviceId);
    CHECK(route.RouteKind == DmDmaRouteKindTranslated && route.CachePolicy == DmDmaCacheCoherent);
    CHECK(route.AddressLimit == 0xFFFFFFFFFFULL && route.Map.Count == 0);
    CHECK(route.Segment == 4 && route.RequesterId == 0x032E);
    // The function is on the root bus, so its path is the function alone.
    CHECK(route.RootBus == 3 && route.PathLength == 1 && route.Path[0] == 0x2E);
    for (unsigned int i = 1; i < DMA_PCI_PATH_MAX; i++) {
        CHECK(route.Path[i] == 0);
    }
    CHECK(g_translatedReads != 0 && g_diagnosticCount == 0);

    // ACS reports source validation but it is off, so the function is a group
    // with its siblings (testing/firmware/pci_isolation_test.c). It has none
    // here, and its description is the same.
    g_translatedConfig[0x104] = PCI_ACS_SOURCE_VALIDATION;
    __CaptureDiagnostics();
    before = route;
    CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_EOK);
    CHECK(!memcmp(&route, &before, sizeof(route)));
    CHECK(g_diagnosticCount == 0);

    // ACS registers that cannot be read refuse the function with one warning
    // from the isolation check.
    g_translatedConfig[0x104] = 0xFF;
    g_translatedConfig[0x105] = 0xFF;
    __CaptureDiagnostics();
    before = route;
    CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&route, &before, sizeof(route)));
    CHECK(__CountDiagnostics("PciDeviceGetFunctionGroup") == 1);
    g_translatedConfig[0x104] = 0;
    g_translatedConfig[0x105] = 0;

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
    CHECK(g_translatedReads == 0 && __CountDiagnostics("PciDeviceGetFunctionGroup") == 0);
    g_captureDiagnostics = 0;

    CHECK(DmDeviceDestroy(function.DeviceId) == OS_EOK);
    CHECK(DmDeviceDestroy(root.DeviceId) == OS_EOK);
}

/**
 * The PCI path of a translated route: the root bus, one step for each bridge
 * from the root down and the function as the last step. A function with more
 * bridges above it than a path can hold is refused with one warning.
 */
static void
__TestPciDmaPath(void)
{
    static const struct PciHostOperations operations = {
        .Read = __ReadTranslatedConfig,
        .Write = __WriteTranslatedConfig,
        .GetDmaDescription = __TestTranslatedDmaRoute
    };
    PciNativeHeader_t header = { 0 };
    PciHost_t host = {
        .Identification = { .HostId = 23, .Segment = 4, .BusStart = 0x40, .BusEnd = 0x60 },
        .Operations = &operations,
        .IsExtended = 1
    };
    PciDevice_t root = { .Host = &host };
    PciDevice_t bridges[DMA_PCI_PATH_MAX];
    PciDevice_t function = { .Host = &host, .Bus = 0x50, .Slot = 5, .Function = 6 };
    DmDmaDescription_t route;
    DmDmaDescription_t before;
    unsigned int depth;
    unsigned int i;

    // Every bridge reads as a Root Port with an ACS capability that reports no
    // bits, so each of them passes the bridge rule and the ACS rule.
    memset(g_translatedConfig, 0, sizeof(g_translatedConfig));
    g_translatedConfig[0x00] = 0x34;
    g_translatedConfig[0x01] = 0x12;
    g_translatedConfig[0x06] = PCI_STATUS_CAPABILITIES_LIST;
    g_translatedConfig[0x34] = 0x40;
    g_translatedConfig[0x40] = PCI_CAPABILITY_ID_EXPRESS;
    g_translatedConfig[0x42] = (PCI_EXPRESS_TYPE_ROOT_PORT << PCI_EXPRESS_TYPE_SHIFT) | 2;
    g_translatedConfig[0x100] = PCI_EXTENDED_CAPABILITY_ID_ACS;
    g_translatedConfig[0x102] = 0x01;

    // Bridge i is on bus 0x40 + i, so the root bus is 0x40. It is function 1
    // of device i + 1. The first bridge is directly below the root.
    host.RootDevice = &root;
    for (i = 0; i < DMA_PCI_PATH_MAX; i++) {
        bridges[i] = (PciDevice_t) {
            .Host = &host, .Parent = i == 0 ? &root : &bridges[i - 1],
            .Bus = 0x40 + i, .Slot = i + 1, .Function = 1, .IsBridge = 1, .Header = &header
        };
    }
    function.Parent = &bridges[0];
    __CreateTranslatedFunction(&function);

    // One bridge above the function, two, and so on up to the most that a path
    // can hold.
    for (depth = 1; depth < DMA_PCI_PATH_MAX; depth++) {
        function.Parent = &bridges[depth - 1];
        __CaptureDiagnostics();
        memset(&route, 0xa5, sizeof(route));
        CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_EOK);
        CHECK(route.Segment == 4 && route.RequesterId == 0x502E);
        CHECK(route.RootBus == 0x40 && route.PathLength == depth + 1);
        for (i = 0; i < depth; i++) {
            CHECK(route.Path[i] == (((i + 1) << 3) | 1));
        }
        CHECK(route.Path[depth] == 0x2E);
        for (i = depth + 1; i < DMA_PCI_PATH_MAX; i++) {
            CHECK(route.Path[i] == 0);
        }
        CHECK(g_diagnosticCount == 0);
    }

    // One bridge more than a path can hold.
    function.Parent = &bridges[DMA_PCI_PATH_MAX - 1];
    __CaptureDiagnostics();
    before = route;
    CHECK(DmDeviceDescribeDma(function.DeviceId, &route) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&route, &before, sizeof(route)));
    CHECK(__CountDiagnostics("4:80:5.6 gets no translated DMA, it has 8 bridges above it") == 1);
    CHECK(__CountDiagnostics("__PciReadDmaPath") == 1);
    g_captureDiagnostics = 0;

    CHECK(DmDeviceDestroy(function.DeviceId) == OS_EOK);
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
    __TestRequestDmaLock();
    __TestRegistrationFailures();
    __TestDescriptionsWithoutProviders();
    __TestPciProvider();
    __TestPciTranslatedRoute();
    __TestPciDmaPath();
    __TestPciDriverLost();
    __TestPciAcpiNode();
    __TestPciStopDma();
    __TestPciInterruptController();
    __TestPublicationFailures();
    __TestPublicationCopies();
    __TestPublicationLifecycle();
    __TestPublicationWithoutDma();
    __TestRp1Providers();
    __TestDmaDescriptions();
    __TestDmaLeases();
    __TestRp1DmaLease();
    __TestRp1DmaLeaseStop();
    __TestRp1ResourcePath();
    CHECK(g_devices.count == 0 && g_registryLocks == 0 && g_pciLocks == 0);
    CHECK(g_rp1LockDepth == 0);
    puts("Device providers: dispatch, ownership, removal during requests, description kinds, PCI access and translated PCI routes passed");
    return 0;
}

// GPIO line requests are covered by platform_bus_test.c and rp1_serial_test.c.
oserr_t DmConsumerGpioLine(struct DmDependencyConsumer* consumer, uuid_t deviceId, uuid_t principal, void* buffer,
    size_t length, const struct DmConsumerRequestRules* rules)
{
    (void)consumer; (void)deviceId; (void)principal; (void)buffer; (void)length; (void)rules;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// Connections requests are covered by platform_bus_test.c and rp1_serial_test.c.
oserr_t DmConsumerConnections(const struct DmDependencyConsumer* consumer, void* buffer, size_t length)
{
    (void)consumer; (void)buffer; (void)length;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// Ethernet hardware and firmware behavior is covered by ethernet_test.c.
// These registry fixtures have neither a firmware tree nor GEM hardware.
// Firmware node answers are covered by ethernet_test.c for the same reason.
oserr_t FdtNodeDescriptionRead(const struct FdtTree* tree, uint32_t node, uint32_t depth, uint32_t offset,
    uint8_t* buffer, uint32_t capacity, uint32_t* length, uint32_t* count)
{
    (void)tree; (void)node; (void)depth; (void)offset; (void)buffer; (void)capacity; (void)length; (void)count;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}
// GEM and UART preparation are covered by ethernet_test.c and
// rp1_serial_test.c. These registry fixtures have neither child, so their
// children have no dependency plan.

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
int DmConsumerWaitingMark(struct DmDependencyConsumer* consumer, struct usched_mtx* busLock, enum DmWaitingLog log)
{ (void)busLock; (void)log; CHECK(consumer->PlanCount == 0); return 0; }
int DmConsumerIsWaiting(const struct DmDependencyConsumer* consumer, struct usched_mtx* busLock)
{ (void)consumer; (void)busLock; CHECK(0); return 0; }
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
{ CHECK(g_dmDmaState.Devices == NULL || g_bindingChecksAllowed); g_drainCalls++; return OS_EOK; }

oserr_t DMAAttachmentBind(uuid_t manager, const OSDmaBindParameters_t* request, OSDmaBindingResult_t* result)
{
    (void)manager;
    CHECK(g_bindingChecksAllowed && g_dmDmaLock.references == 1);
    CHECK(request->Attachment == g_bindingCheckRequest.Attachment &&
          request->Principal == g_bindingCheckRequest.Principal &&
          request->RequestId == g_bindingCheckRequest.RequestId);
    *result = g_bindingCheckResult;
    return OS_EOK;
}
