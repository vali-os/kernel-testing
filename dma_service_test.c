/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Exercise deviced registration, binding and recovery against the native kernel.
 */

// Use the real kernel manager, grants, grouping and binding implementation.
// Only scheduler, hardware and the syscall transport are replaced here. The
// SHM contexts are the small fakes below, so a binding can have a DMA context
// open (__BindWithContext).
#define DMA_BOUND_REAL_SHM
#include "dma_attachment_support.inc"
// For __asan_address_is_poisoned, which tells if deviced has freed a record.
#include <sanitizer/asan_interface.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

// The SHM device contexts of the recovery group cases. A context is one byte
// of g_testContexts, and has no mappings. The kernel takes a reference on it
// for a cancel pass and for the stop cleanup, revokes it when its recovery
// group is blocked and cleans it when the stop completes. The counts tell the
// cases which of those happened.
static char         g_testContexts[16];
static unsigned int g_contextReferences;
static unsigned int g_contextRevokes;
static unsigned int g_contextStops;

static void __CheckTestContext(void* context)
{
    assert((char*)context >= g_testContexts && (char*)context < g_testContexts + sizeof(g_testContexts));
}
static oserr_t __TestContextAcquire(void* context)
{ __CheckTestContext(context); g_contextReferences++; return OS_EOK; }
static void __TestContextRelease(void* context)
{
    __CheckTestContext(context);
    assert(g_contextReferences != 0);
    g_contextReferences--;
}
static oserr_t __TestContextRevoke(void* context)
{ __CheckTestContext(context); g_contextRevokes++; return OS_EOK; }
static oserr_t __TestContextCompleteStop(void* context)
{ __CheckTestContext(context); g_contextStops++; return OS_EOK; }

static const DMABindingContextOps_t g_testContextOps = {
    .Acquire = __TestContextAcquire,
    .Release = __TestContextRelease,
    .Revoke = __TestContextRevoke,
    .CompleteStop = __TestContextCompleteStop
};

oserr_t CapabilityVerify(Capabilities_t capability)
{ (void)capability; return OS_EOK; }
oserr_t MemorySpaceCopyFromUser(void* to, const void* from, size_t size)
{ return __CopyProviderUser((void*)from, to, size, false); }
oserr_t MemorySpaceCopyToUser(void* to, const void* from, size_t size)
{ return __CopyProviderUser(to, (void*)from, size, true); }
#include "../kernel/api/dma_attachment.c"

#define Syscall_DmaManagerCreate ScDmaManagerCreate
#define Syscall_DmaAttachmentRegister ScDmaAttachmentRegister
#define Syscall_DmaManagerReadEvents ScDmaManagerReadEvents
#define Syscall_DmaAttachmentRemove ScDmaAttachmentRemove
static oserr_t __TestAttachmentBind(uuid_t manager, const OSDmaBindParameters_t* parameters, OSDmaBindingResult_t* result);
#define Syscall_DmaAttachmentBind __TestAttachmentBind
#define Syscall_DmaAttachmentPrepareStop ScDmaAttachmentPrepareStop
static oserr_t __TestCompleteStop(uuid_t manager, const OSDmaStopTicket_t* ticket);
#define Syscall_DmaAttachmentCompleteStop __TestCompleteStop
// A small fake of the three domain calls. It records what deviced asked for
// and answers with the status a test chooses. The native kernel has no IOMMU
// unit here, so a successful translated registration registers a direct
// attachment in the native manager instead. That gives deviced a real
// attachment ID, so binding, events and removal run through the kernel code.
struct __TestDomainCalls {
    unsigned int                          Creates;
    unsigned int                          Registers;
    unsigned int                          Destroys;
    oserr_t                               CreateStatus;
    oserr_t                               RegisterStatus;
    oserr_t                               DestroyStatus;
    uint64_t                              NextDomain;
    OSDmaDomainParameters_t               LastCreate;
    OSDmaTranslatedAttachmentParameters_t LastRegister;
    OSDmaDomainId_t                       LastDestroy;
    uint64_t                              LastAttachment;
    bool                                  AttachmentLiveAtDestroy;
};
static struct __TestDomainCalls g_domainCalls = { .NextDomain = 100 };

static oserr_t __TestDomainCreate(uuid_t manager, const OSDmaDomainParameters_t* parameters, OSDmaDomainId_t* domain)
{
    assert(manager != UUID_INVALID && parameters != NULL && domain != NULL);
    g_domainCalls.Creates++;
    g_domainCalls.LastCreate = *parameters;
    if (g_domainCalls.CreateStatus != OS_EOK) return g_domainCalls.CreateStatus;
    domain->Value = g_domainCalls.NextDomain++;
    return OS_EOK;
}
static oserr_t __TestDomainDestroy(uuid_t manager, const OSDmaDomainId_t* domain)
{
    assert(manager != UUID_INVALID && domain != NULL);
    g_domainCalls.Destroys++;
    g_domainCalls.LastDestroy = *domain;
    g_domainCalls.AttachmentLiveAtDestroy = g_domainCalls.LastAttachment != 0 &&
        __FindTestAttachment(g_manager, g_domainCalls.LastAttachment) != NULL;
    return g_domainCalls.DestroyStatus;
}
static oserr_t __TestRegisterTranslated(uuid_t manager, const OSDmaTranslatedAttachmentParameters_t* parameters,
                                        OSDmaAttachmentId_t* attachment)
{
    OSDmaAttachmentParameters_t direct = { 0 };
    oserr_t status;

    // A registration always follows a successful create of the same domain.
    assert(manager != UUID_INVALID && parameters != NULL && attachment != NULL);
    assert(parameters->Domain.Value != 0 && parameters->Domain.Value < g_domainCalls.NextDomain);
    g_domainCalls.Registers++;
    g_domainCalls.LastRegister = *parameters;
    if (g_domainCalls.RegisterStatus != OS_EOK) return g_domainCalls.RegisterStatus;
    direct = (OSDmaAttachmentParameters_t) {
        .Version = DMA_ATTACHMENT_VERSION, .Device = parameters->Device, .Host = g_domainCalls.LastCreate.Host,
        .RequesterGroup = g_domainCalls.LastCreate.Host, .ResetGroup = parameters->ResetGroup,
        .AddressLimit = parameters->AddressLimit, .CachePolicy = SHMDeviceCacheCoherent, .RangeCount = 1,
        .Ranges = {{ .PhysicalBase = 0x1000, .DeviceBase = 0x2000, .Length = 0x1000 }}
    };
    status = ScDmaAttachmentRegister(manager, &direct, attachment);
    if (status == OS_EOK) g_domainCalls.LastAttachment = attachment->Value;
    return status;
}
// The native kernel here has direct attachments only, so it cannot apply its
// rule of one process per domain. A test sets g_bindStatus to the refusal that
// the kernel would give.
static oserr_t g_bindStatus;
static oserr_t __TestAttachmentBind(uuid_t manager, const OSDmaBindParameters_t* parameters, OSDmaBindingResult_t* result)
{
    if (g_bindStatus != OS_EOK) return g_bindStatus;
    return ScDmaAttachmentBind(manager, parameters, result);
}
#define Syscall_DmaDomainCreate __TestDomainCreate
#define Syscall_DmaDomainDestroy __TestDomainDestroy
#define Syscall_DmaAttachmentRegisterTranslated __TestRegisterTranslated
#include "../librt/libddk/system/dma/attachment.c"

#ifndef DMA_SERVICE_SOURCE
#define DMA_SERVICE_SOURCE "../services/deviced/core/dma.c"
#endif
// Every allocation of dma.c goes through this wrapper. A test sets
// g_failServiceAllocation to n to make the n-th allocation from then on fail.
// 0 lets every allocation through, which is also the state after a failure.
static unsigned int g_failServiceAllocation;
static void* __ServiceCalloc(size_t count, size_t size)
{
    if (g_failServiceAllocation != 0 && --g_failServiceAllocation == 0) return NULL;
    return calloc(count, size);
}
#define calloc __ServiceCalloc
#include DMA_SERVICE_SOURCE
#undef calloc
#ifndef DMA_SERVICE_DEVICE_SOURCE
#define DMA_SERVICE_DEVICE_SOURCE "../services/deviced/core/dma-device.c"
#endif
#include DMA_SERVICE_DEVICE_SOURCE
#ifndef DMA_SERVICE_RECOVERY_SOURCE
#define DMA_SERVICE_RECOVERY_SOURCE "../services/deviced/core/dma-recovery.c"
#endif
#include DMA_SERVICE_RECOVERY_SOURCE

#include <sys_device_service_server.h>
static int __ReplyBinding(struct gracht_message* message, oserr_t result, uuid_t binding, uint64_t generation,
                          uint32_t flags);
#define sys_device_dma_bind_response __ReplyBinding
#include "../services/deviced/core/requests.c"
#undef sys_device_dma_bind_response

// requests.c holds the table of the driver events, so its handler is linked.
// No driver event reaches this test.
void DmHandleRegisterProtocol(uuid_t deviceID, const char* protocolName, uint16_t protocolID)
{ (void)deviceID; (void)protocolName; (void)protocolID; abort(); }
// requests.c also holds the table of the processd events. No driver exit
// reaches this test. Its tests are in testing/firmware/deviced_shutdown_test.c.
void DmHandleDriverExit(uuid_t process, uint64_t principal, int exitCode, bool crashed)
{ (void)process; (void)principal; (void)exitCode; (void)crashed; abort(); }
static bool g_failBindingReply;
static oserr_t g_bindingReplyStatus;
static OSDmaBindingResult_t g_bindingReply;
static uint32_t g_bindingReplyFlags;
static int __ReplyBinding(struct gracht_message* message, oserr_t result, uuid_t binding, uint64_t generation,
                          uint32_t flags)
{
    (void)message;
    g_bindingReplyStatus = result;
    g_bindingReply = (OSDmaBindingResult_t) { .Handle = binding, .Generation = generation };
    g_bindingReplyFlags = flags;
    return g_failBindingReply ? -1 : 0;
}

// The runner builds with DMA_ATTACHMENT_WARNING_TEST and DMA_ATTACHMENT_LOG_TEST,
// so every WARNING and ERROR in the fixture lands here. Tests compare counts
// before and after one call and look at the last formatted line.
static unsigned int g_warnings;
static unsigned int g_errors;
static char g_lastWarning[512];
static char g_lastError[512];
void TestDmaWarning(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(g_lastWarning, sizeof(g_lastWarning), format, arguments);
    va_end(arguments);
    g_warnings++;
}
void TestDmaError(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(g_lastError, sizeof(g_lastError), format, arguments);
    va_end(arguments);
    g_errors++;
}

// Device 1 is the host root. Devices 2 and 3 have direct routes, and devices
// 4 and 5 have translated routes. Devices 6 to 10 are the PCI functions of
// the recovery group cases (__TestFunctionGroups and __TestRp1Group): two
// functions that are each their own DMA host, the RP1 function, and two RP1
// children whose DMA host is the RP1 function. Devices 11 to 13 are three
// functions of one PCI device that form a function group (__SetGroup). Devices
// 14 to 16 are the platform devices of __TestDirectDeviceGroups, and the devices
// from 17 on fill the table of routes (__TestTableLimit).
#define TEST_TRANSLATED_END   6
#define TEST_FIRST_FUNCTION   6
#define TEST_SECOND_FUNCTION  7
#define TEST_RP1_FUNCTION     8
#define TEST_RP1_FIRST_CHILD  9
#define TEST_RP1_SECOND_CHILD 10
#define TEST_GROUP_FIRST      11
#define TEST_GROUP_SECOND     12
#define TEST_GROUP_THIRD      13
#define TEST_GROUP_COUNT      3
#define TEST_DIRECT_FIRST     14
#define TEST_DIRECT_SECOND    15
#define TEST_BUS_TRANSLATED   16
#define TEST_TABLE_FIRST      17
#define TEST_TABLE_END        (TEST_TABLE_FIRST + DMA_MANAGER_MAX_ATTACHMENTS + 1)
#define TEST_DEVICE_COUNT     TEST_TABLE_END
struct usched_mtx g_dmDevicesLock;
static DmDevice_t g_testDevices[TEST_DEVICE_COUNT];
static Device_t g_testDescriptions[TEST_DEVICE_COUNT];
static DmDmaDescription_t g_testRoutes[TEST_DEVICE_COUNT];
// What __Describe answers per device. OS_EOK gives the route in g_testRoutes.
static oserr_t g_describeStatus[TEST_DEVICE_COUNT];
static unsigned int g_prepares;
// The DMA uses that __Prepare granted. A grant whose lease is no longer counted
// in DmaLeases was released (__LeasesReleased).
static unsigned int g_grants;
static bool g_subscription;
static unsigned int g_describes;
static oserr_t g_queueCreateStatus;
static oserr_t g_queueSubscribeStatus;
static unsigned int g_queueReleases;
static bool g_failRecoveryJob;
static unsigned int g_stopCalls;
static unsigned int g_completeCalls;
static oserr_t g_stopStatus;
static oserr_t g_completeStatus;
static OSTimestamp_t g_testTime = { .Seconds = 100 };
static unsigned int g_sleepCalls;
// Runs in place of the failure of the second sleep. It gets the length of the
// sleep in milliseconds.
static void (*g_sleepHook)(unsigned int milliseconds);
int usched_job_sleep(const struct timespec* until)
{
    OSTimestamp_t wakeAt = { .Seconds = until->tv_sec, .Nanoseconds = until->tv_nsec };
    OSTimestamp_t length;

    assert(g_dmDmaLock.references == 0 && OSTimestampCompare(&wakeAt, &g_testTime) > 0);
    OSTimestampSubtract(&length, &wakeAt, &g_testTime);
    g_testTime = wakeAt;
    if (g_sleepHook != NULL) {
        g_sleepHook((unsigned int)(length.Seconds * 1000 + length.Nanoseconds / 1000000));
        return 0;
    }
    return ++g_sleepCalls == 2 ? -1 : 0;
}

uuid_t usched_job_queue(usched_task_fn entry, void* argument)
{
    (void)argument;
    assert(entry == __DmaRecoveryJob && g_subscription);
    assert(g_dmDmaLock.references == 1);
    return g_failRecoveryJob ? UUID_INVALID : 91;
}
void usched_job_yield(void) {}
uuid_t usched_notification_handle(void) { return UUID_INVALID; }
oserr_t OSGetTime(enum OSTimeSource source, OSTimestamp_t* time)
{ assert(source == OSTimeSource_MONOTONIC); *time = g_testTime; return OS_EOK; }
oserr_t OSNotificationQueueWait(OSHandle_t* queue, struct ioset_event* events, int maxEvents,
                               int pollEvents, OSTimestamp_t* deadline, int* count, OSAsyncContext_t* context)
{
    (void)queue; (void)events; (void)maxEvents; (void)pollEvents; (void)deadline; (void)count; (void)context;
    assert(g_dmDmaLock.references == 0);
    return OS_EUNKNOWN;
}
static oserr_t __TestCompleteStop(uuid_t manager, const OSDmaStopTicket_t* ticket)
{
    assert(g_dmDmaLock.references == 1 && g_stopCalls != 0 && g_stopStatus == OS_EOK);
    g_completeCalls++;
    if (g_completeStatus != OS_EOK) return g_completeStatus;
    return ScDmaAttachmentCompleteStop(manager, ticket);
}

void usched_mtx_init(struct usched_mtx* mutex, int type)
{ memset(mutex, 0, sizeof(*mutex)); mutex->type = type; }
void usched_mtx_lock(struct usched_mtx* mutex)
{ assert(mutex->references == 0); mutex->references = 1; }
void usched_mtx_unlock(struct usched_mtx* mutex)
{ assert(mutex->references == 1); mutex->references = 0; }
oserr_t Syscall_HandleDestroy(uuid_t handle)
{ return DestroyHandle(handle); }

// Queue transport is inspected separately from kernel event contents. Native
// manager tests already exercise handle-set subscription and notification.
oserr_t OSNotificationQueueCreate(unsigned int flags, OSHandle_t* queue)
{ (void)flags; if (g_queueCreateStatus != OS_EOK) return g_queueCreateStatus; queue->ID = 90; return OS_EOK; }
oserr_t OSNotificationQueueCtrl(OSHandle_t* queue, int operation, OSHandle_t* handle, struct ioset_event* event)
{
    assert(queue->ID == 90 && operation == IOSET_ADD && event->events == IOSETIN);
    assert(handle->ID == g_dmDmaState.Manager && g_dmDmaState.Devices == NULL);
    if (g_queueSubscribeStatus != OS_EOK) return g_queueSubscribeStatus;
    g_subscription = true;
    return OS_EOK;
}
oserr_t OSHandleRelease(OSHandle_t* handle)
{ g_queueReleases++; handle->ID = UUID_INVALID; return OS_EOK; }

DmDevice_t* DmDeviceFindLocked(uuid_t id)
{
    assert(g_dmDevicesLock.references == 1);
    return id < TEST_DEVICE_COUNT && g_testDevices[id].Device != NULL ? &g_testDevices[id] : NULL;
}
oserr_t DmDeviceRequestAcquire(uuid_t id, DmDevice_t** output)
{
    DmDevice_t* device;
    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(id);
    if (device == NULL || device->State == DmDeviceRemoving) {
        usched_mtx_unlock(&g_dmDevicesLock);
        return OS_EBUSY;
    }
    device->ActiveRequests++;
    *output = device;
    usched_mtx_unlock(&g_dmDevicesLock);
    return OS_EOK;
}
void DmDeviceRequestRelease(DmDevice_t* device)
{ assert(device->ActiveRequests != 0); device->ActiveRequests--; }
// The registry check of devices.c, whose own tests are the device provider
// tests of testing/firmware/platform-test.sh. Compares the full principal.
oserr_t DmDeviceCheckDriver(uuid_t id, uint64_t principal)
{
    DmDevice_t* device;
    oserr_t status = OS_EOK;
    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(id);
    if (device == NULL) {
        status = OS_ENOENT;
    } else if (device->State == DmDeviceRemoving) {
        status = OS_EBUSY;
    } else if (principal == 0 || device->DriverId == UUID_INVALID || device->DriverPrincipal != principal) {
        status = OS_EPERMISSIONS;
    }
    usched_mtx_unlock(&g_dmDevicesLock);
    return status;
}

static oserr_t __Describe(void* context, DmDmaDescription_t* description)
{
    unsigned int index = (unsigned int)(uintptr_t)context;
    assert(g_dmDevicesLock.references == 0 && g_testDevices[index].ActiveRequests == 1);
    g_describes++;
    if (g_describeStatus[index] != OS_EOK) {
        return g_describeStatus[index];
    }
    *description = g_testRoutes[index];
    return OS_EOK;
}
static oserr_t __Prepare(void* context, uuid_t principal, DmDmaDescription_t* description)
{
    unsigned int index = (unsigned int)(uintptr_t)context;
    oserr_t      status;
    assert(principal != UUID_INVALID);
    // The lease is counted before the bus is asked (__DevicePrepareDma).
    assert(DmDeviceDmaInUse(index));
    g_prepares++;
    status = __Describe(context, description);
    if (status == OS_EOK) {
        g_grants++;
    }
    return status;
}
// The number of granted leases that the DMA service has released again, read
// from the lease counts of the registry.
static unsigned int __LeasesReleased(void)
{
    unsigned int held = 0;
    for (unsigned int i = 0; i < TEST_DEVICE_COUNT; i++) {
        held += g_testDevices[i].DmaLeases;
    }
    assert(held <= g_grants);
    return g_grants - held;
}
static const DmDeviceBusOperations_t g_testOperations = {
    .DescribeDma = __Describe, .PrepareDma = __Prepare
};

// A device without a DMA route (OS_ENOTSUPPORTED from DescribeDma, as the
// ACPI bus answers for every device that is not direct) is no failure and
// logs no warning. The ACPI bus logs it once per device at trace level. Any
// other answer is a failure and is still logged as a warning.
static void __TestNoDmaRoute(void)
{
    DmDmaDescription_t description;
    unsigned int       warnings = g_warnings;
    enum DmDeviceState state = g_testDevices[2].State;

    g_testDevices[2].State = DmDeviceNoDriver;
    g_describeStatus[2] = OS_ENOTSUPPORTED;
    assert(DmDeviceDescribeDma(2, &description) == OS_ENOTSUPPORTED);
    assert(g_warnings == warnings);

    g_describeStatus[2] = OS_EUNKNOWN;
    assert(DmDeviceDescribeDma(2, &description) == OS_EUNKNOWN);
    assert(g_warnings == warnings + 1 && strstr(g_lastWarning, "DescribeDma device 2 failed") != NULL);
    g_describeStatus[2] = OS_EOK;
    g_testDevices[2].State = state;
}

static void __TestStartupFailures(void)
{
    unsigned int releases = g_queueReleases;

    g_failAllocation = 0;
    assert(DmDmaInitialize() == OS_EOOM && g_dmDmaState.ManagerState == DmDmaManagerUnavailable);
    g_failAllocation = -1;
    assert(DmDmaInitialize() == OS_ECANCELLED);
    __Drain();
    assert(g_manager == NULL);
    memset(&g_dmDmaState, 0, sizeof(g_dmDmaState));

    g_queueCreateStatus = OS_EOOM;
    assert(DmDmaInitialize() == OS_EOOM && g_dmDmaState.ManagerState == DmDmaManagerUnavailable);
    assert(g_dmDmaState.Manager == UUID_INVALID && g_dmDmaState.ManagerState == DmDmaManagerUnavailable);
    assert(DmDmaInitialize() == OS_ECANCELLED && g_queueReleases == releases);
    __Drain();
    assert(g_manager == NULL);
    memset(&g_dmDmaState, 0, sizeof(g_dmDmaState));
    g_queueCreateStatus = OS_EOK;

    g_queueSubscribeStatus = OS_EUNKNOWN;
    assert(DmDmaInitialize() == OS_EUNKNOWN && g_dmDmaState.ManagerState == DmDmaManagerUnavailable);
    assert(g_dmDmaState.Manager == UUID_INVALID && g_dmDmaState.ManagerState == DmDmaManagerUnavailable);
    assert(DmDmaInitialize() == OS_ECANCELLED && g_queueReleases == releases + 1);
    __Drain();
    assert(g_manager == NULL);
    memset(&g_dmDmaState, 0, sizeof(g_dmDmaState));
    g_queueSubscribeStatus = OS_EOK;
    g_failRecoveryJob = true;
    assert(DmDmaInitialize() == OS_EOOM && g_dmDmaState.ManagerState == DmDmaManagerUnavailable);
    assert(g_queueReleases == releases + 2);
    assert(DmDmaInitialize() == OS_ECANCELLED);
    __Drain();
    assert(g_manager == NULL);
    memset(&g_dmDmaState, 0, sizeof(g_dmDmaState));
    g_failRecoveryJob = false;
}

static void __TestRegistration(void)
{
    OSDmaAttachmentId_t first;
    DmDmaAttachment_t* entry;
    DMAAttachment_t* native;
    unsigned int i;
    unsigned int describes;

    for (i = 1; i < 4; i++) {
        g_testDescriptions[i].Id = i;
        g_testDevices[i].Device = &g_testDescriptions[i];
        g_testDevices[i].Bus.Operations = &g_testOperations;
        g_testDevices[i].Bus.Context = (void*)(uintptr_t)i;
        g_testRoutes[i] = (DmDmaDescription_t) {
            .HostId = 1, .AddressLimit = 0x2fff, .CachePolicy = DmDmaCacheNonCoherent,
            .Map = { .Count = 1, .Ranges = {{ .PhysicalBase = 0x1000, .DeviceBase = 0x2000, .Length = 0x1000 }} }
        };
    }
    g_testDevices[1].Bus.Operations = NULL;
    assert(DmDmaInitialize() == OS_EOK && g_subscription);
    assert(DmDmaRegisterDevice(1) == OS_EOK);
    assert(__FindDmaDevice(1)->RouteState == DmDmaRouteUnavailable && g_manager->Registry.Attachments.count == 0);
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    entry = __FindDmaDevice(2);
    // Only a translated route has a domain record.
    assert(__FindDmaDevice(1)->Domain == NULL && entry->Domain == NULL);
    first = entry->Id;
    native = __FindTestAttachment(g_manager, first.Value);
    assert(native != NULL && native->Configuration.AddressLimit == 0x2fff);
    assert(DmDmaRegisterDevice(2) == OS_EOK && entry->Id.Value == first.Value);
    assert(g_manager->Registry.Attachments.count == 1 && g_prepares == 0 && __LeasesReleased() == 0);
    g_failAllocation = 0;
    assert(DmDmaRegisterDevice(3) == OS_EOOM);
    assert(__FindDmaDevice(3)->Id.Value == 0);
    assert(g_manager->Registry.Attachments.count == 1);
    g_failAllocation = -1;
    describes = g_describes;
    g_testRoutes[3].AddressLimit = UINT64_MAX;
    g_testRoutes[3].Map.Ranges[0].DeviceBase = 0x3000;
    // Failed output copying must also preserve the saved registration input.
    g_failCopy = 1;
    assert(DmDmaRegisterDevice(3) == OS_EINVALPARAMS);
    assert(__FindDmaDevice(3)->Id.Value == 0);
    g_failCopy = -1;
    assert(DmDmaRegisterDevice(3) == OS_EOK);
    assert(g_manager->Registry.Attachments.count == 2 && g_describes == describes);
    assert(__FindTestAttachment(g_manager, __FindDmaDevice(3)->Id.Value)->Configuration.AddressLimit == 0x2fff);
    assert(__FindTestAttachment(g_manager, __FindDmaDevice(3)->Id.Value)->Configuration.Ranges[0].DeviceBase == 0x2000);
    assert(__FindTestAttachment(g_manager, __FindDmaDevice(3)->Id.Value)->RecoveryGroup == native->RecoveryGroup);
    assert(DmDmaRemoveDevice(2) == OS_EBUSY);
    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    assert(__FindDmaDevice(2) == NULL && g_dmDmaState.Hosts->Devices == 1);
    g_testDevices[3].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(3) == OS_EOK && g_dmDmaState.Hosts == NULL);
    // Invalid and failed-copy registrations can be removed without trying to
    // register again. Keep the fault enabled to catch a hidden registration call.
    g_testDevices[2].State = DmDeviceNoDriver;
    g_testRoutes[2].Map.Count = 0;
    assert(DmDmaRegisterDevice(2) == OS_EINVALPARAMS);
    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    g_testDevices[2].State = DmDeviceNoDriver;
    g_testRoutes[2].Map.Count = 1;
    g_failCopy = 1;
    assert(DmDmaRegisterDevice(2) == OS_EINVALPARAMS);
    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    g_failCopy = -1;
    g_testDevices[1].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(1) == OS_EOK && g_dmDmaState.Devices == NULL);
}

static void __TestBinding(MSContextSecurity_t* service, MSContextSecurity_t* driver)
{
    OSDmaBindingResult_t first = { 0 };
    OSDmaBindingResult_t result = { 0 };
    uint32_t flags = 0;
    DmDmaAttachment_t* entry;
    uint64_t principal = driver->GlobalHandleID;
    struct gracht_message message = { 0 };
    unsigned int prepares = g_prepares;
    unsigned int releases = __LeasesReleased();

    g_testDevices[1].State = DmDeviceNoDriver;
    g_testDevices[2].State = DmDeviceNoDriver;
    g_testDevices[2].DriverId = 99;
    g_testDevices[2].DriverPrincipal = principal;
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    entry = __FindDmaDevice(2);
    assert(DmDmaBind(principal, 2, 0, &result, &flags) == OS_EINVALPARAMS);
    assert(DmDmaBind(principal, 2, 1, &result, NULL) == OS_EINVALPARAMS);
    assert(DmDmaBind(principal, 2, UINT64_MAX, &result, &flags) == OS_EOVERFLOW);
    assert(DmDmaBind(principal + (1ULL << 32), 2, 1, &result, &flags) == OS_EPERMISSIONS);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckControlLocked(2, principal + (1ULL << 32)) == OS_EPERMISSIONS);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(g_prepares == prepares && entry->Binding.RequestId == 0);
    // An assigned full-width identity must fail the narrow bus boundary, never
    // silently operate as the driver whose low 32 bits happen to match.
    g_testDevices[2].DriverPrincipal = principal + (1ULL << 32);
    assert(DmDmaBind(principal + (1ULL << 32), 2, 1, &result, &flags) == OS_EOVERFLOW);
    assert(g_prepares == prepares);
    g_testDevices[2].DriverPrincipal = principal;

    g_failAllocation = 0;
    assert(DmDmaBind(principal, 2, 1, &result, &flags) == OS_EOOM);
    g_failAllocation = -1;
    assert(entry->Binding.Lease == NULL && entry->Binding.RequestId == 0);
    assert(g_prepares == prepares + 1 && __LeasesReleased() == releases + 1);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckControlLocked(2, principal) == OS_ECANCELLED);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(DmDmaBeginHostStart(1) == OS_EOK && g_dmDmaLock.references == 1);
    DmDmaEndHostStart();
    message.security.principal = principal;
    sys_device_dma_bind_invocation(&message, 2, 1);
    assert(g_bindingReplyStatus == OS_EPERMISSIONS && g_bindingReply.Handle == UUID_INVALID);
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal += 1ULL << 32;
    sys_device_dma_bind_invocation(&message, 2, 1);
    assert(g_bindingReplyStatus == OS_EPERMISSIONS && g_prepares == prepares + 1);
    message.security.principal = principal;
    g_failBindingReply = true;
    // A direct route carries no DMA_CONTEXT_* flags in the reply.
    g_bindingReplyFlags = UINT32_MAX;
    sys_device_dma_bind_invocation(&message, 2, 1);
    assert(g_bindingReplyStatus == OS_EOK && entry->Binding.Lease != NULL);
    assert(g_bindingReplyFlags == 0);
    first = g_bindingReply;
    g_failBindingReply = false;
    sys_device_dma_bind_invocation(&message, 2, 1);
    result = g_bindingReply;
    assert(g_bindingReplyStatus == OS_EOK);
    assert(first.Handle == result.Handle && first.Generation == result.Generation);
    assert(g_prepares == prepares + 2 && g_testDevices[2].DmaLeases == 1);
    assert(DmDmaBind(principal, 2, 2, &result, &flags) == OS_EBUSY);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckAssignmentLocked(2, principal + 1) == OS_EPERMISSIONS);
    assert(DmDmaCheckControlLocked(2, principal) == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);

    // Close in the driver security group. The next bind must drain idle itself,
    // release exactly one lease and preserve history before preparing another.
    g_current = driver;
    assert(DestroyHandle(first.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckControlLocked(2, principal) != OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(DmDmaBind(principal, 2, 1, &result, &flags) == OS_ECANCELLED);
    assert(entry->Binding.Lease == NULL && entry->Binding.RequestId == 1);
    flags = UINT32_MAX;
    assert(DmDmaBind(principal, 2, 2, &result, &flags) == OS_EOK);
    assert(result.Generation > first.Generation && flags == 0);
    g_current = driver;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckControlLocked(2, principal) != OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(DmDmaBind(principal, 2, 1, &result, &flags) == OS_ECANCELLED);
    g_testRoutes[2].AddressLimit++;
    assert(DmDmaBind(principal, 2, 3, &result, &flags) == OS_ECANCELLED);
    assert(entry->RouteState == DmDmaRouteChanged && entry->Binding.Lease == NULL && entry->Binding.RequestId == 2);
    g_testRoutes[2].AddressLimit--;
    prepares = g_prepares;
    assert(DmDmaBind(principal, 2, 3, &result, &flags) == OS_ECANCELLED && g_prepares == prepares);
    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    g_testDevices[1].State = DmDeviceRemoving;
}

// The DMA step of the cleanup after a driver's process has ended
// (DmDmaForgetDriver, called by DmDeviceDriverLost). While the binding handle
// is open the lease is held, and the saved binding stays. Once the kernel's
// idle event is read, the lease is released, and
// the saved principal, request ID and result are cleared. The next driver of
// the device may then bind it, even with the same request ID.
static void __TestForgetDriver(MSContextSecurity_t* service, MSContextSecurity_t* driver,
                               MSContextSecurity_t* next)
{
    OSDmaBindingResult_t result = { 0 };
    uint32_t flags = 0;
    DmDmaAttachment_t* entry;
    uint64_t principal = driver->GlobalHandleID;
    uint64_t nextPrincipal = next->GlobalHandleID;
    unsigned int releases;

    g_testDevices[1].State = DmDeviceNoDriver;
    g_testDevices[2].State = DmDeviceNoDriver;
    g_testDevices[2].DriverId = 99;
    g_testDevices[2].DriverPrincipal = principal;
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    entry = __FindDmaDevice(2);
    assert(DmDmaBind(principal, 2, 5, &result, &flags) == OS_EOK && entry->Binding.Lease != NULL);
    releases = __LeasesReleased();

    // The driver has ended, and its device turns new requests away. The
    // binding handle is not closed yet.
    g_testDevices[2].State = DmDeviceDriverEnded;
    assert(DmDmaForgetDriver(2, principal) == OS_EBUSY);
    assert(entry->Binding.Lease != NULL && entry->Binding.Principal == principal);
    assert(entry->Binding.RequestId == 5 && entry->Binding.Result.Generation == result.Generation);
    assert(__LeasesReleased() == releases && g_testDevices[2].DmaLeases == 1);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckAssignmentLocked(2, nextPrincipal) == OS_EPERMISSIONS);
    usched_mtx_unlock(&g_dmDmaLock);

    // A host that cannot stop its hardware keeps its bus guards, the lease
    // included, so the answer says that waiting cannot help.
    entry->Host->State = DmDmaHostStopUnsupported;
    assert(DmDmaForgetDriver(2, principal) == OS_ENOTSUPPORTED);
    assert(entry->Binding.Lease != NULL && entry->Binding.Principal == principal && __LeasesReleased() == releases);
    entry->Host->State = DmDmaHostReady;

    // The kernel closes the handles of the dead process, which queues the
    // idle event of the binding.
    g_current = driver;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    assert(DmDmaForgetDriver(2, principal) == OS_EOK);
    assert(entry->Binding.Lease == NULL && __LeasesReleased() == releases + 1 && g_testDevices[2].DmaLeases == 0);
    assert(entry->Binding.Principal == 0 && entry->Binding.RequestId == 0);
    assert(entry->Binding.Result.Handle == UUID_INVALID && entry->Binding.Result.Generation == 0);
    assert(!entry->Binding.Idle);
    // A second look finds nothing left to do.
    assert(DmDmaForgetDriver(2, principal) == OS_EOK && __LeasesReleased() == releases + 1);

    // The device gets the next driver.
    g_testDevices[2].State = DmDeviceNoDriver;
    g_testDevices[2].DriverId = 100;
    g_testDevices[2].DriverPrincipal = nextPrincipal;
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckAssignmentLocked(2, nextPrincipal) == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    flags = UINT32_MAX;
    assert(DmDmaBind(nextPrincipal, 2, 5, &result, &flags) == OS_EOK && flags == 0);
    assert(entry->Binding.Principal == nextPrincipal && entry->Binding.Lease != NULL);

    // A binding saved for another principal is left as it is.
    assert(DmDmaForgetDriver(2, principal) == OS_EBUSY);
    g_current = next;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    assert(DmDmaForgetDriver(2, principal) == OS_EOK);
    assert(entry->Binding.Lease == NULL && entry->Binding.Principal == nextPrincipal);
    assert(entry->Binding.RequestId == 5);

    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    g_testDevices[2].DriverId = 99;
    g_testDevices[2].DriverPrincipal = principal;
    g_testDevices[1].State = DmDeviceRemoving;
}

// A lease that the cleanup after a driver's exit could not release, because
// the host could not stop its hardware, is released later by DMA recovery.
// The device was unbound since, so the saved binding of the ended driver is
// cleared with it and the next driver passes the assignment check. The idle
// lease of a driver that is still bound keeps its saved binding.
static void __TestLateLeaseRelease(MSContextSecurity_t* service, MSContextSecurity_t* driver,
                                   MSContextSecurity_t* next)
{
    OSDmaBindingResult_t result = { 0 };
    uint32_t flags = 0;
    DmDmaAttachment_t* entry;
    uint64_t principal = driver->GlobalHandleID;
    uint64_t nextPrincipal = next->GlobalHandleID;
    unsigned int releases;

    g_testDevices[1].State = DmDeviceNoDriver;
    g_testDevices[2].State = DmDeviceNoDriver;
    g_testDevices[2].DriverId = 99;
    g_testDevices[2].DriverPrincipal = principal;
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    entry = __FindDmaDevice(2);
    assert(DmDmaBind(principal, 2, 7, &result, &flags) == OS_EOK && entry->Binding.Lease != NULL);
    releases = __LeasesReleased();

    // The driver is still bound when its binding goes idle. The lease goes,
    // and the saved binding stays, so no other driver can bind meanwhile.
    g_current = driver;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
    assert(entry->Binding.Lease == NULL && __LeasesReleased() == releases + 1);
    assert(entry->Binding.Principal == principal && entry->Binding.RequestId == 7);
    assert(DmDmaCheckAssignmentLocked(2, nextPrincipal) == OS_EPERMISSIONS);
    usched_mtx_unlock(&g_dmDmaLock);

    // The driver binds again, ends, and its host cannot stop its hardware,
    // so the cleanup is told the lease is kept and unbinds the device anyway.
    assert(DmDmaBind(principal, 2, 8, &result, &flags) == OS_EOK && entry->Binding.Lease != NULL);
    g_testDevices[2].State = DmDeviceDriverEnded;
    entry->Host->State = DmDmaHostStopUnsupported;
    assert(DmDmaForgetDriver(2, principal) == OS_ENOTSUPPORTED);
    g_testDevices[2].DriverId = UUID_INVALID;
    g_testDevices[2].DriverPrincipal = 0;
    g_testDevices[2].State = DmDeviceNoDriver;
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckAssignmentLocked(2, nextPrincipal) == OS_EPERMISSIONS);
    usched_mtx_unlock(&g_dmDmaLock);

    // Later the lease is released after all. The saved binding of the ended
    // driver goes with it, and the next driver is accepted.
    entry->Host->State = DmDmaHostReady;
    g_current = driver;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
    assert(entry->Binding.Lease == NULL && __LeasesReleased() == releases + 2);
    assert(entry->Binding.Principal == 0 && entry->Binding.RequestId == 0);
    assert(entry->Binding.Result.Generation == 0);
    assert(DmDmaCheckAssignmentLocked(2, nextPrincipal) == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);

    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    g_testDevices[2].DriverId = 99;
    g_testDevices[2].DriverPrincipal = principal;
    g_testDevices[1].State = DmDeviceRemoving;
}

// Gives devices 4 and 5 the translated routes a PCI function on segment 2
// would get. Their requester IDs are 03:02.0 and 03:03.0, behind the bridge
// 01:01.0 on root bus 1.
static void __SetTranslatedRoutes(void)
{
    unsigned int i;

    for (i = 4; i < TEST_TRANSLATED_END; i++) {
        g_testDescriptions[i].Id = i;
        g_testDevices[i].Device = &g_testDescriptions[i];
        g_testDevices[i].Bus.Operations = &g_testOperations;
        g_testDevices[i].Bus.Context = (void*)(uintptr_t)i;
        g_testDevices[i].State = DmDeviceNoDriver;
        g_testRoutes[i] = (DmDmaDescription_t) {
            .HostId = 1, .RouteKind = DmDmaRouteKindTranslated, .AddressLimit = 0x2fff,
            .CachePolicy = DmDmaCacheCoherent, .Segment = 2, .RequesterId = 0x0300 | ((i - 2) << 3),
            .RootBus = 1, .PathLength = 2, .Path = { 0x08, (uint8_t)((i - 2) << 3) },
            .RootWindowCount = 2, .RootWindows = {
                { .Space = PciAddressMemory32, .BusBase = 0x10000000, .PhysicalBase = 0x10000000,
                  .Length = 0x1000000 },
                { .Space = PciAddressMemory64, .Attributes = PCI_WINDOW_PREFETCHABLE,
                  .BusBase = 0x8000000000ULL, .PhysicalBase = 0x8000000000ULL, .Length = 0x100000000ULL } }
        };
    }
}

static void __RemoveTestDevice(uuid_t device)
{
    g_testDevices[device].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(device) == OS_EOK && __FindDmaDevice(device) == NULL);
    g_testDevices[device].State = DmDeviceNoDriver;
}

// Tells whether deviced has freed a domain record. The runner always builds
// with AddressSanitizer, which marks freed memory as unusable. Ask right after
// the removal, before the memory can be used again.
static bool __DomainRecordIsFreed(const DmDmaDomain_t* domain)
{ return __asan_address_is_poisoned(domain) != 0; }

// The domain record is made with the device record, before the kernel is asked
// for a domain. An invalid route never gets as far as the kernel, so its record
// stays as it was made. Removing the device frees it without a destroy.
static void __TestDomainRecordBeforeCreate(void)
{
    DmDmaAttachment_t* entry;
    DmDmaDomain_t* domain;
    unsigned int creates = g_domainCalls.Creates;
    unsigned int destroys = g_domainCalls.Destroys;

    __SetTranslatedRoutes();
    g_testRoutes[5].RequesterId = 0x10318;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    entry = __FindDmaDevice(5);
    assert(entry->RouteState == DmDmaRouteReady && entry->Domain != NULL);
    domain = entry->Domain;
    assert(domain->State == DmDmaDomainNotCreated && domain->Members == 1 && domain->Id.Value == 0);
    assert(g_dmDmaState.Domains == domain && domain->Next == NULL && domain->LowestDevice == 5);
    assert(g_domainCalls.Creates == creates);

    __RemoveTestDevice(5);
    assert(__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    __SetTranslatedRoutes();
}

// A direct route never reaches the domain calls. A translated route creates a
// domain with exactly one requester and one device, then registers the device
// into it with the host as reset group.
static void __TestTranslatedRegistration(void)
{
    static const OSDmaRequester_t noRequester = { 0 };
    static const struct PciAddressWindow noWindow = { 0 };
    DmDmaAttachment_t* entry;
    DmDmaDomain_t* record;
    OSDmaDomainId_t domain;
    unsigned int i;

    assert(g_domainCalls.Creates == 0 && g_domainCalls.Registers == 0 && g_domainCalls.Destroys == 0);
    __SetTranslatedRoutes();
    assert(DmDmaRegisterDevice(4) == OS_EOK);
    entry = __FindDmaDevice(4);
    assert(g_domainCalls.Creates == 1 && g_domainCalls.Registers == 1);
    assert(entry->RouteState == DmDmaRouteReady && entry->Host != NULL && entry->Host->Devices == 1);
    assert(g_domainCalls.LastCreate.Version == DMA_ATTACHMENT_VERSION && g_domainCalls.LastCreate.Flags == 0);
    assert(g_domainCalls.LastCreate.Host == 1);
    assert(g_domainCalls.LastCreate.RequesterCount == 1 && g_domainCalls.LastCreate.DeviceCount == 1);
    assert(g_domainCalls.LastCreate.AddressLimit == 0x2fff);
    assert(g_domainCalls.LastCreate.Requesters[0].Kind == DMA_REQUESTER_PCI);
    assert(g_domainCalls.LastCreate.Requesters[0].Segment == 2);
    assert(g_domainCalls.LastCreate.Requesters[0].Id == 0x0310);
    assert(g_domainCalls.LastCreate.Requesters[0].RootBus == 1);
    assert(g_domainCalls.LastCreate.Requesters[0].PathLength == 2);
    assert(!memcmp(g_domainCalls.LastCreate.Requesters[0].Path, g_testRoutes[4].Path, DMA_PCI_PATH_MAX));
    assert(g_domainCalls.LastCreate.Requesters[0].Path[0] == 0x08);
    assert(g_domainCalls.LastCreate.Requesters[0].Path[1] == 0x10);
    assert(g_domainCalls.LastCreate.Requesters[0].Reserved[0] == 0);
    assert(g_domainCalls.LastCreate.Requesters[0].Reserved[1] == 0);
    assert(g_domainCalls.LastCreate.Devices[0] == 4);
    for (i = 1; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        assert(!memcmp(&g_domainCalls.LastCreate.Requesters[i], &noRequester, sizeof(noRequester)));
        assert(g_domainCalls.LastCreate.Devices[i] == 0);
    }
    // The memory windows of the requester's root, once, as the route lists them.
    assert(g_domainCalls.LastCreate.WindowCount == 2);
    assert(!memcmp(g_domainCalls.LastCreate.Windows, g_testRoutes[4].RootWindows, 2 * sizeof(struct PciAddressWindow)));
    for (i = 2; i < DMA_DOMAIN_MAX_WINDOWS; i++) {
        assert(!memcmp(&g_domainCalls.LastCreate.Windows[i], &noWindow, sizeof(noWindow)));
    }
    assert(entry->Domain->Id.Value != 0 && entry->Id.Value != 0);
    assert(entry->Domain->State == DmDmaDomainCreated && entry->Domain->Members == 1);
    assert(g_domainCalls.LastRegister.Version == DMA_ATTACHMENT_VERSION);
    assert(g_domainCalls.LastRegister.Device == 4 && g_domainCalls.LastRegister.ResetGroup == 1);
    assert(g_domainCalls.LastRegister.Domain.Value == entry->Domain->Id.Value);
    assert(g_domainCalls.LastRegister.AddressLimit == 0x2fff);
    assert(__FindTestAttachment(g_manager, entry->Id.Value) != NULL);
    domain = entry->Domain->Id;

    // A registered device is not registered again.
    assert(DmDmaRegisterDevice(4) == OS_EOK);
    assert(g_domainCalls.Creates == 1 && g_domainCalls.Registers == 1 && entry->Domain->Id.Value == domain.Value);

    // A failed step 2 keeps the domain. The retry repeats only step 2, in the
    // same domain, because a second create would find the requester taken.
    g_domainCalls.RegisterStatus = OS_EOOM;
    assert(DmDmaRegisterDevice(5) == OS_EOOM);
    entry = __FindDmaDevice(5);
    assert(g_domainCalls.Creates == 2 && g_domainCalls.Registers == 2);
    assert(entry->Domain->Id.Value != 0 && entry->Domain->Id.Value != domain.Value && entry->Id.Value == 0);
    assert(entry->Domain->State == DmDmaDomainCreated && entry->Domain->Members == 1);
    record = entry->Domain;
    assert(g_domainCalls.LastCreate.Requesters[0].Id == 0x0318 && g_domainCalls.LastCreate.Devices[0] == 5);
    domain = entry->Domain->Id;
    g_domainCalls.RegisterStatus = OS_EOK;
    assert(DmDmaRegisterDevice(5) == OS_EOK);
    assert(g_domainCalls.Creates == 2 && g_domainCalls.Registers == 3);
    assert(g_domainCalls.LastRegister.Domain.Value == domain.Value && entry->Domain->Id.Value == domain.Value);
    assert(entry->Domain == record && record->State == DmDmaDomainCreated && record->Members == 1);
    assert(entry->Id.Value != 0 && entry->Host->Devices == 2);
    // Both records are in the list, the newest first.
    assert(g_dmDmaState.Domains == record && record->Next == __FindDmaDevice(4)->Domain);

    // Removal takes the attachment away first and destroys the domain after it.
    __RemoveTestDevice(5);
    assert(g_domainCalls.Destroys == 1 && g_domainCalls.LastDestroy.Value == domain.Value);
    assert(!g_domainCalls.AttachmentLiveAtDestroy && g_dmDmaState.Hosts->Devices == 1);
    assert(__DomainRecordIsFreed(record));
    assert(g_dmDmaState.Domains == __FindDmaDevice(4)->Domain && g_dmDmaState.Domains->Next == NULL);

    // A destroy that fails is logged as an error with the domain ID, and the
    // record is removed anyway. The last device of the host frees its record.
    record = __FindDmaDevice(4)->Domain;
    domain = record->Id;
    g_domainCalls.DestroyStatus = OS_EBUSY;
    g_errors = 0;
    __RemoveTestDevice(4);
    g_domainCalls.DestroyStatus = OS_EOK;
    assert(g_domainCalls.Destroys == 2 && g_domainCalls.LastDestroy.Value == domain.Value);
    assert(g_errors == 1 && strstr(g_lastError, "device 4 domain") != NULL);
    assert(__DomainRecordIsFreed(record));
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);

    // A record with a domain but no attachment still destroys the domain, and
    // never asks the kernel to remove an attachment.
    g_domainCalls.RegisterStatus = OS_EINVALPARAMS;
    assert(DmDmaRegisterDevice(4) == OS_EINVALPARAMS);
    g_domainCalls.RegisterStatus = OS_EOK;
    domain = __FindDmaDevice(4)->Domain->Id;
    assert(domain.Value != 0 && __FindDmaDevice(4)->Id.Value == 0);
    i = g_manager->Registry.Attachments.count;
    __RemoveTestDevice(4);
    assert(g_domainCalls.Destroys == 3 && g_domainCalls.LastDestroy.Value == domain.Value);
    assert(g_manager->Registry.Attachments.count == i && g_dmDmaState.Hosts == NULL);
}

// Device 5 asks for a domain while device 4 holds one on the same host. The
// kernel refuses it with status. Device 5 must end up without DMA: route
// unavailable, out of its host record, OS_EOK returned and one warning.
static void __ExpectDomainRefused(oserr_t status, bool lastOfHost)
{
    DmDmaAttachment_t* entry;
    DmDmaDomain_t* domain;
    unsigned int creates = g_domainCalls.Creates;
    unsigned int registers = g_domainCalls.Registers;
    unsigned int destroys = g_domainCalls.Destroys;
    char code[16];

    if (!lastOfHost) {
        assert(DmDmaRegisterDevice(4) == OS_EOK && g_dmDmaState.Hosts->Devices == 1);
        creates++;
        registers++;
    }
    g_domainCalls.CreateStatus = status;
    g_warnings = 0;
    assert(DmDmaRegisterDevice(5) == OS_EOK);
    g_domainCalls.CreateStatus = OS_EOK;
    entry = __FindDmaDevice(5);
    assert(entry != NULL && entry->RouteState == DmDmaRouteUnavailable && entry->Host == NULL);
    // The device keeps its domain record, which remembers the refusal.
    assert(entry->Domain != NULL);
    domain = entry->Domain;
    assert(domain->State == DmDmaDomainRefused && domain->Members == 1);
    assert(entry->Domain->Id.Value == 0 && entry->Id.Value == 0);
    assert(g_domainCalls.Creates == creates + 1 && g_domainCalls.Registers == registers);
    snprintf(code, sizeof(code), ": %u", status);
    assert(g_warnings == 1 && strstr(g_lastWarning, "device 5 gets no DMA") != NULL);
    assert(strstr(g_lastWarning, "segment 2 requester 0x0318") != NULL && strstr(g_lastWarning, code) != NULL);
    if (lastOfHost) {
        assert(g_dmDmaState.Hosts == NULL);
    } else {
        assert(g_dmDmaState.Hosts != NULL && g_dmDmaState.Hosts->Devices == 1);
    }

    // The device is not tried again, and the rest of the host still registers.
    assert(DmDmaRegisterDevice(5) == OS_EOK && g_domainCalls.Creates == creates + 1);
    if (lastOfHost) {
        assert(DmDmaRegisterDevice(4) == OS_EOK && g_dmDmaState.Hosts->Devices == 1);
    }
    assert(__FindDmaDevice(4)->Id.Value != 0);
    assert(entry->Domain == domain && domain->State == DmDmaDomainRefused);

    // The kernel has no domain for device 5, so there is none to destroy.
    __RemoveTestDevice(5);
    assert(__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    __RemoveTestDevice(4);
    assert(g_domainCalls.Destroys == destroys + 1);
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

static void __TestTranslatedRefusals(void)
{
    static const oserr_t refusals[] = { OS_ENOTSUPPORTED, OS_ENOENT, OS_ETIMEOUT, OS_EBUSY };
    DmDmaAttachment_t* entry;
    DmDmaDomain_t* domain;
    unsigned int creates;
    unsigned int destroys;
    unsigned int i;

    __SetTranslatedRoutes();
    for (i = 0; i < SIZEOF_ARRAY(refusals); i++) {
        __ExpectDomainRefused(refusals[i], false);
        __ExpectDomainRefused(refusals[i], true);
    }

    // Any other error is returned. Nothing is saved, and the next registration
    // tries step 1 again.
    g_domainCalls.CreateStatus = OS_EOOM;
    creates = g_domainCalls.Creates;
    assert(DmDmaRegisterDevice(5) == OS_EOOM);
    g_domainCalls.CreateStatus = OS_EOK;
    entry = __FindDmaDevice(5);
    assert(entry->RouteState == DmDmaRouteReady && entry->Domain->Id.Value == 0 && entry->Id.Value == 0);
    domain = entry->Domain;
    assert(domain->State == DmDmaDomainNotCreated && domain->Members == 1);
    assert(entry->Host != NULL && entry->Host->Devices == 1 && g_domainCalls.Creates == creates + 1);
    assert(DmDmaRegisterDevice(5) == OS_EOK && g_domainCalls.Creates == creates + 2);
    assert(entry->Domain->Id.Value != 0 && entry->Id.Value != 0);
    assert(entry->Domain == domain && domain->State == DmDmaDomainCreated && domain->Members == 1);
    __RemoveTestDevice(5);

    // A device can be removed before its domain was created. There is nothing
    // to destroy then.
    destroys = g_domainCalls.Destroys;
    g_domainCalls.CreateStatus = OS_EOOM;
    assert(DmDmaRegisterDevice(5) == OS_EOOM);
    g_domainCalls.CreateStatus = OS_EOK;
    domain = __FindDmaDevice(5)->Domain;
    assert(domain->State == DmDmaDomainNotCreated);
    __RemoveTestDevice(5);
    assert(__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);

    // Each kind is checked for what it needs before the kernel is called. A
    // translated route has no ranges, is coherent and has a 16-bit requester ID.
    creates = g_domainCalls.Creates;
    g_testRoutes[5].Map.Count = 1;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].Map.Count = 0;
    g_testRoutes[5].CachePolicy = DmDmaCacheNonCoherent;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].CachePolicy = DmDmaCacheCoherent;
    g_testRoutes[5].RequesterId = 0x10318;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].RequesterId = 0x0318;
    assert(g_domainCalls.Creates == creates && g_dmDmaState.Hosts == NULL);
}

// Removing a device whose domain exists in the kernel needs a manager that is
// Ready. Otherwise every record is kept, and the removal can be tried again. A
// domain record without a domain in the kernel does not need the manager.
static void __TestDomainRemovalWithoutManager(void)
{
    static const oserr_t failures[] = { OS_EOOM, OS_ENOENT };
    DmDmaAttachment_t* entry;
    DmDmaDomain_t* domain;
    OSDmaDomainId_t id;
    unsigned int destroys = g_domainCalls.Destroys;
    unsigned int i;

    // Step 2 fails, so device 4 has a domain and no attachment.
    __SetTranslatedRoutes();
    g_domainCalls.RegisterStatus = OS_EOOM;
    assert(DmDmaRegisterDevice(4) == OS_EOOM);
    g_domainCalls.RegisterStatus = OS_EOK;
    entry = __FindDmaDevice(4);
    domain = entry->Domain;
    id = domain->Id;

    g_testDevices[4].State = DmDeviceRemoving;
    g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
    assert(DmDmaRemoveDevice(4) == OS_ECANCELLED);
    assert(__FindDmaDevice(4) == entry && entry->Domain == domain && entry->Host->Devices == 1);
    assert(!__DomainRecordIsFreed(domain) && domain->State == DmDmaDomainCreated && domain->Members == 1);
    assert(domain->Id.Value == id.Value && g_domainCalls.Destroys == destroys);
    g_dmDmaState.ManagerState = DmDmaManagerReady;
    __RemoveTestDevice(4);
    assert(__DomainRecordIsFreed(domain));
    assert(g_domainCalls.Destroys == destroys + 1 && g_domainCalls.LastDestroy.Value == id.Value);

    // The record is NotCreated after OS_EOOM and Refused after OS_ENOENT.
    for (i = 0; i < SIZEOF_ARRAY(failures); i++) {
        g_domainCalls.CreateStatus = failures[i];
        assert(DmDmaRegisterDevice(5) == (failures[i] == OS_ENOENT ? OS_EOK : failures[i]));
        g_domainCalls.CreateStatus = OS_EOK;
        domain = __FindDmaDevice(5)->Domain;
        assert(domain->State == (failures[i] == OS_ENOENT ? DmDmaDomainRefused : DmDmaDomainNotCreated));
        g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
        __RemoveTestDevice(5);
        g_dmDmaState.ManagerState = DmDmaManagerReady;
        assert(__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys + 1);
    }
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

// Only the last device to leave a domain record destroys the domain, and only
// that device needs a Ready manager. The other members are made here and call
// __LeaveDmaDomain directly, because DmDmaRemoveDevice also needs the manager
// to remove an attachment. __TestGroupOrders removes real members.
static void __TestLastMemberDestroysDomain(void)
{
    DmDmaAttachment_t second = { .Device = 5 };
    DmDmaAttachment_t third = { .Device = 6 };
    DmDmaDomain_t* domain;
    OSDmaDomainId_t id;
    unsigned int destroys = g_domainCalls.Destroys;

    __SetTranslatedRoutes();
    assert(DmDmaRegisterDevice(4) == OS_EOK);
    domain = __FindDmaDevice(4)->Domain;
    id = domain->Id;
    second.Domain = domain;
    domain->Members++;

    // The first of two members leaves, and the domain stays.
    __RemoveTestDevice(4);
    assert(!__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    assert(domain->State == DmDmaDomainCreated && domain->Members == 1 && domain->Id.Value == id.Value);

    // The same without a manager.
    third.Domain = domain;
    domain->Members++;
    usched_mtx_lock(&g_dmDmaLock);
    g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
    assert(__LeaveDmaDomain(&third) == OS_EOK);
    assert(third.Domain == NULL && !__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    assert(domain->State == DmDmaDomainCreated && domain->Members == 1 && domain->Id.Value == id.Value);

    // The last member needs the manager. Nothing changes without one.
    assert(__LeaveDmaDomain(&second) == OS_ECANCELLED);
    assert(second.Domain == domain && !__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    assert(domain->State == DmDmaDomainCreated && domain->Members == 1 && domain->Id.Value == id.Value);
    g_dmDmaState.ManagerState = DmDmaManagerReady;
    assert(__LeaveDmaDomain(&second) == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(second.Domain == NULL && __DomainRecordIsFreed(domain));
    assert(g_domainCalls.Destroys == destroys + 1 && g_domainCalls.LastDestroy.Value == id.Value);
}

// Device 5 is registered while the given allocation of deviced fails. Nothing of
// the device may be left behind, and one error with the given text is logged.
static void __ExpectRecordAllocationFailure(unsigned int allocation, const char* text)
{
    unsigned int devices = g_dmDmaState.DeviceCount;
    unsigned int creates = g_domainCalls.Creates;

    g_errors = 0;
    g_failServiceAllocation = allocation;
    assert(DmDmaRegisterDevice(5) == OS_EOOM);
    assert(g_failServiceAllocation == 0);
    assert(g_errors == 1 && strstr(g_lastError, text) != NULL);
    assert(__FindDmaDevice(5) == NULL && g_dmDmaState.DeviceCount == devices);
    assert(g_domainCalls.Creates == creates);
}

// deviced allocates the device record first, then the host record if the host
// has none yet, and then the domain record.
static void __TestRecordAllocationFailures(void)
{
    __SetTranslatedRoutes();

    // Device 5 is the only device of the host.
    __ExpectRecordAllocationFailure(2, "DmDmaRegisterDevice: host 1 record allocation failed");
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
    assert(DmDmaRegisterDevice(5) == OS_EOK && __FindDmaDevice(5)->Id.Value != 0);
    __RemoveTestDevice(5);

    __ExpectRecordAllocationFailure(3, "__JoinDmaDomain: device 5 domain record allocation failed");
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
    assert(DmDmaRegisterDevice(5) == OS_EOK && __FindDmaDevice(5)->Id.Value != 0);
    __RemoveTestDevice(5);

    // Device 4 keeps the host record, so no host record is allocated.
    assert(DmDmaRegisterDevice(4) == OS_EOK && g_dmDmaState.Hosts->Devices == 1);
    __ExpectRecordAllocationFailure(2, "__JoinDmaDomain: device 5 domain record allocation failed");
    assert(g_dmDmaState.Hosts != NULL && g_dmDmaState.Hosts->Devices == 1);
    assert(DmDmaRegisterDevice(5) == OS_EOK && __FindDmaDevice(5)->Id.Value != 0);
    assert(g_dmDmaState.Hosts->Devices == 2);
    __RemoveTestDevice(5);
    __RemoveTestDevice(4);
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

// Gives a device the bus operations of a bus that cannot stop DMA, and a direct
// route with the given DMA host.
static void __SetDirectDevice(uuid_t device, uuid_t host)
{
    g_testDescriptions[device].Id = device;
    g_testDevices[device].Device = &g_testDescriptions[device];
    g_testDevices[device].Bus.Operations = &g_testOperations;
    g_testDevices[device].Bus.Context = (void*)(uintptr_t)device;
    g_testDevices[device].State = DmDeviceNoDriver;
    g_testRoutes[device] = (DmDmaDescription_t) {
        .HostId = host, .AddressLimit = 0x2fff, .CachePolicy = DmDmaCacheNonCoherent,
        .Map = { .Count = 1, .Ranges = {{ .PhysicalBase = 0x1000, .DeviceBase = 0x2000, .Length = 0x1000 }} }
    };
}

// Fills the table with devices that have a route. The next one is refused with
// one warning and leaves no record. It is taken once a place is free again.
// Removes every device.
static void __ExpectTableHoldsAllRoutes(void)
{
    const uuid_t last = TEST_TABLE_END - 1;
    unsigned int warnings;

    for (uuid_t device = TEST_TABLE_FIRST; device < last; device++) {
        assert(DmDmaRegisterDevice(device) == OS_EOK && __FindDmaDevice(device)->Id.Value != 0);
    }
    assert(g_dmDmaState.DeviceCount == DMA_MANAGER_MAX_ATTACHMENTS);

    warnings = g_warnings;
    assert(DmDmaRegisterDevice(last) == OS_EOVERFLOW);
    assert(g_warnings == warnings + 1 && strstr(g_lastWarning, "has no place") != NULL);
    assert(__FindDmaDevice(last) == NULL && g_dmDmaState.DeviceCount == DMA_MANAGER_MAX_ATTACHMENTS);

    // A device that is in the table is not asked for a place again, and a
    // device without a route needs none.
    assert(DmDmaRegisterDevice(TEST_TABLE_FIRST) == OS_EOK);
    g_describeStatus[last] = OS_ENOTSUPPORTED;
    assert(DmDmaRegisterDevice(last) == OS_EOK);
    assert(__FindDmaDevice(last)->RouteState == DmDmaRouteUnavailable);
    __RemoveTestDevice(last);
    g_describeStatus[last] = OS_EOK;
    assert(g_dmDmaState.DeviceCount == DMA_MANAGER_MAX_ATTACHMENTS);

    __RemoveTestDevice(TEST_TABLE_FIRST);
    assert(DmDmaRegisterDevice(last) == OS_EOK && __FindDmaDevice(last)->Id.Value != 0);
    for (uuid_t device = TEST_TABLE_FIRST + 1; device < TEST_TABLE_END; device++) {
        __RemoveTestDevice(device);
    }
    assert(g_dmDmaState.DeviceCount == 0 && g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

// The table holds DMA_MANAGER_MAX_ATTACHMENTS devices with a route. A device
// without a route takes no place, and neither does one whose route was dropped,
// before and after its removal.
static void __TestTableLimit(void)
{
    __SetTranslatedRoutes();
    assert(g_dmDmaState.Devices == NULL && g_dmDmaState.DeviceCount == 0);

    // As many devices without a route as the table has places, and one more.
    for (uuid_t device = TEST_TABLE_FIRST; device < TEST_TABLE_END; device++) {
        __SetDirectDevice(device, device);
        g_describeStatus[device] = OS_ENOTSUPPORTED;
        assert(DmDmaRegisterDevice(device) == OS_EOK);
        assert(__FindDmaDevice(device)->RouteState == DmDmaRouteUnavailable);
    }
    assert(g_dmDmaState.DeviceCount == 0);
    assert(DmDmaRegisterDevice(5) == OS_EOK && g_dmDmaState.DeviceCount == 1);
    __RemoveTestDevice(5);
    for (uuid_t device = TEST_TABLE_FIRST; device < TEST_TABLE_END; device++) {
        __RemoveTestDevice(device);
        g_describeStatus[device] = OS_EOK;
    }
    __ExpectTableHoldsAllRoutes();

    // The kernel refuses the domain of device 5, so its route is dropped and
    // its place is free. The removal must not free a place again.
    g_domainCalls.CreateStatus = OS_ENOTSUPPORTED;
    assert(DmDmaRegisterDevice(5) == OS_EOK);
    g_domainCalls.CreateStatus = OS_EOK;
    assert(__FindDmaDevice(5)->RouteState == DmDmaRouteUnavailable && g_dmDmaState.DeviceCount == 0);
    __RemoveTestDevice(5);
    assert(g_dmDmaState.DeviceCount == 0);
    __ExpectTableHoldsAllRoutes();
}

// A host that no device with a route names cannot start, and waiting cannot help
// (OS_ENOTSUPPORTED). That holds for a device without a route as well. While the
// DMA service is not ready, every host gets OS_ECANCELLED.
static void __TestUnknownHostStart(void)
{
    __SetDirectDevice(TEST_DIRECT_FIRST, TEST_DIRECT_FIRST);
    assert(DmDmaBeginHostStart(TEST_DIRECT_FIRST) == OS_ENOTSUPPORTED && g_dmDmaLock.references == 0);
    g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
    assert(DmDmaBeginHostStart(TEST_DIRECT_FIRST) == OS_ECANCELLED && g_dmDmaLock.references == 0);
    g_dmDmaState.ManagerState = DmDmaManagerReady;

    g_describeStatus[TEST_DIRECT_FIRST] = OS_ENOTSUPPORTED;
    assert(DmDmaRegisterDevice(TEST_DIRECT_FIRST) == OS_EOK);
    assert(DmDmaBeginHostStart(TEST_DIRECT_FIRST) == OS_ENOTSUPPORTED && g_dmDmaLock.references == 0);
    __RemoveTestDevice(TEST_DIRECT_FIRST);
    g_describeStatus[TEST_DIRECT_FIRST] = OS_EOK;

    assert(DmDmaRegisterDevice(TEST_DIRECT_FIRST) == OS_EOK);
    assert(DmDmaBeginHostStart(TEST_DIRECT_FIRST) == OS_EOK && g_dmDmaLock.references == 1);
    DmDmaEndHostStart();
    __RemoveTestDevice(TEST_DIRECT_FIRST);
}

// Device 5 has a route with a wrong PCI path. It is refused before the kernel
// is asked for a domain or an attachment. Restores the valid routes.
static void __ExpectPathRefused(void)
{
    unsigned int creates = g_domainCalls.Creates;

    g_errors = 0;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    assert(g_errors == 1 && strstr(g_lastError, "device 5 has an invalid route") != NULL);
    assert(g_domainCalls.Creates == creates && __FindDmaDevice(5)->Id.Value == 0);
    __RemoveTestDevice(5);
    __SetTranslatedRoutes();
}

// The PCI path of a route, checked with the rules of the kernel. A translated
// PCI route needs one, and every other route must not have one.
static void __TestTranslatedPaths(void)
{
    static const DmDmaDescription_t direct = {
        .HostId = 1, .AddressLimit = 0x2fff, .CachePolicy = DmDmaCacheCoherent,
        .Map = { .Count = 1, .Ranges = {{ .PhysicalBase = 0x1000, .DeviceBase = 0x2000, .Length = 0x1000 }} }
    };
    static const DmDmaDescription_t deviceTree = {
        .HostId = 1, .RouteKind = DmDmaRouteKindTranslated, .RequesterKind = DmDmaRequesterDeviceTree,
        .RequesterId = 0x100, .AddressLimit = UINT64_MAX, .CachePolicy = DmDmaCacheCoherent
    };
    const DmDmaDescription_t* others[] = { &direct, &deviceTree };
    DmDmaDescription_t*       route = &g_testRoutes[5];
    unsigned int              i;

    __SetTranslatedRoutes();

    // The length and the unused steps.
    route->PathLength = 0;
    memset(route->Path, 0, sizeof(route->Path));
    __ExpectPathRefused();
    route->PathLength = DMA_PCI_PATH_MAX + 1;
    __ExpectPathRefused();
    route->Path[2] = 0x08;
    __ExpectPathRefused();
    route->Path[DMA_PCI_PATH_MAX - 1] = 0x08;
    __ExpectPathRefused();

    // The last step is the function 03:03.0. Behind a bridge it is not on the
    // root bus, and without a bridge it is.
    route->Path[1] = 0x10;
    __ExpectPathRefused();
    route->RootBus = 3;
    __ExpectPathRefused();
    route->PathLength = 1;
    route->Path[0] = 0x18;
    route->Path[1] = 0;
    __ExpectPathRefused();

    // The function on root bus 3, and behind as many bridges as a path holds.
    route->RootBus = 3;
    route->PathLength = 1;
    route->Path[0] = 0x18;
    route->Path[1] = 0;
    assert(DmDmaRegisterDevice(5) == OS_EOK);
    assert(g_domainCalls.LastCreate.Requesters[0].RootBus == 3);
    assert(g_domainCalls.LastCreate.Requesters[0].PathLength == 1);
    __RemoveTestDevice(5);
    __SetTranslatedRoutes();
    for (i = 0; i < DMA_PCI_PATH_MAX - 1; i++) {
        route->Path[i] = (uint8_t)(0x20 + i);
    }
    route->Path[DMA_PCI_PATH_MAX - 1] = 0x18;
    route->PathLength = DMA_PCI_PATH_MAX;
    assert(DmDmaRegisterDevice(5) == OS_EOK);
    assert(!memcmp(g_domainCalls.LastCreate.Requesters[0].Path, route->Path, DMA_PCI_PATH_MAX));
    __RemoveTestDevice(5);

    // A direct route and a Device Tree route leave every field at zero.
    for (i = 0; i < SIZEOF_ARRAY(others); i++) {
        *route = *others[i];
        assert(DmDmaRegisterDevice(5) == OS_EOK);
        __RemoveTestDevice(5);
        *route = *others[i];
        route->RootBus = 1;
        __ExpectPathRefused();
        *route = *others[i];
        route->PathLength = 1;
        __ExpectPathRefused();
        *route = *others[i];
        route->Path[DMA_PCI_PATH_MAX - 1] = 1;
        __ExpectPathRefused();
    }
    assert(g_dmDmaState.Hosts == NULL);
}

// __SameDmaDescription decides whether a route changed between registration
// and binding. The kind, the segment, the requester ID and the PCI path are
// part of it.
static void __TestTranslatedDescriptionChanges(void)
{
    DmDmaDescription_t left;
    DmDmaDescription_t right;

    __SetTranslatedRoutes();
    left = g_testRoutes[4];
    right = left;
    assert(__SameDmaDescription(&left, &right));
    right.RequesterId++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.Segment++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.RouteKind = DmDmaRouteKindDirect;
    assert(!__SameDmaDescription(&left, &right));

    // The domain was built with the saved PCI path, so another path makes
    // another route. Unused steps do not count.
    right = left;
    right.RootBus++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.PathLength++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.Path[0]++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.Path[1]++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.Path[DMA_PCI_PATH_MAX - 1]++;
    assert(__SameDmaDescription(&left, &right));

    // The domain was built with the saved root windows, so other windows make
    // another route. Unused window entries do not count.
    right = left;
    right.RootWindowCount--;
    assert(!__SameDmaDescription(&left, &right));

    right = left;
    right.RequesterKind = DmDmaRequesterDeviceTree;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.RootWindows[1].PhysicalBase++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.RootWindows[DM_DMA_MAX_ROOT_WINDOWS - 1].Length = 1;
    assert(__SameDmaDescription(&left, &right));
}

static void __TestDeviceTreeTranslatedRegistration(void)
{
    DmDmaAttachment_t* entry;
    DmDmaDescription_t saved = g_testRoutes[5];

    __SetTranslatedRoutes();
    g_testRoutes[5] = (DmDmaDescription_t) {
        .HostId = 1,
        .RouteKind = DmDmaRouteKindTranslated,
        .RequesterKind = DmDmaRequesterDeviceTree,
        .Segment = 0,
        .RequesterId = 0x100,
        .AddressLimit = UINT64_MAX,
        .CachePolicy = DmDmaCacheNonCoherent,
        .RootWindowCount = 0
    };

    assert(DmDmaRegisterDevice(5) == OS_EOK);
    entry = __FindDmaDevice(5);
    assert(entry != NULL && entry->RouteState == DmDmaRouteReady);
    assert(g_domainCalls.LastCreate.Requesters[0].Kind == DMA_REQUESTER_DEVICE_TREE);
    assert(g_domainCalls.LastCreate.Requesters[0].Segment == 0);
    assert(g_domainCalls.LastCreate.Requesters[0].Id == 0x100);
    assert(g_domainCalls.LastCreate.Requesters[0].RootBus == 0);
    assert(g_domainCalls.LastCreate.Requesters[0].PathLength == 0);
    assert(g_domainCalls.LastCreate.WindowCount == 0);
    __RemoveTestDevice(5);

    // Invalid Device Tree translated descriptions are refused before Create.
    g_testRoutes[5].RootWindowCount = 1;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].RootWindowCount = 0;

    g_testRoutes[5].Segment = 1;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].Segment = 0;

    g_testRoutes[5].RequesterId = 0;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);

    g_testRoutes[5].RequesterId = UINT32_MAX;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].RequesterId = 0x100;

    g_testRoutes[5].CachePolicy = DmDmaCacheUnknown;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);

    g_testRoutes[5] = saved;
}

static void __TestAcpiTranslatedRegistration(void)
{
    DmDmaAttachment_t* entry;
    DmDmaDescription_t saved = g_testRoutes[5];

    __SetTranslatedRoutes();
    g_testRoutes[5] = (DmDmaDescription_t) {
        .HostId = 1,
        .RouteKind = DmDmaRouteKindTranslated,
        .RequesterKind = DmDmaRequesterAcpi,
        .Segment = 0,
        .RequesterId = 0,
        .AddressLimit = UINT64_MAX,
        .CachePolicy = DmDmaCacheNonCoherent,
        .RootWindowCount = 0
    };
    strcpy(g_testRoutes[5].AcpiPath, "\\_SB_.USB3");

    assert(DmDmaRegisterDevice(5) == OS_EOK);
    entry = __FindDmaDevice(5);
    assert(entry != NULL && entry->RouteState == DmDmaRouteReady);
    assert(g_domainCalls.LastCreate.Requesters[0].Kind == DMA_REQUESTER_ACPI);
    assert(g_domainCalls.LastCreate.Requesters[0].Segment == 0);
    assert(g_domainCalls.LastCreate.Requesters[0].Id == 0);
    assert(g_domainCalls.LastCreate.WindowCount == 0);
    assert(strcmp(g_domainCalls.LastCreate.AcpiPath, "\\_SB_.USB3") == 0);
    __RemoveTestDevice(5);

    // Invalid ACPI paths and nonzero Segment/RequesterId are refused before Create.
    g_testRoutes[5].AcpiPath[0] = 'U';
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].AcpiPath[0] = '\\';

    g_testRoutes[5].AcpiPath[OSFIRMWAREDMA_PATH_LENGTH - 1] = 'x';
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].AcpiPath[OSFIRMWAREDMA_PATH_LENGTH - 1] = '\0';

    g_testRoutes[5].Segment = 1;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].Segment = 0;

    g_testRoutes[5].RequesterId = 7;
    assert(DmDmaRegisterDevice(5) == OS_EINVALPARAMS);
    __RemoveTestDevice(5);
    g_testRoutes[5].RequesterId = 0;

    g_testRoutes[5] = saved;
}

// The window list of a domain request (DmDmaGatherDomainWindows). Each route
// carries the memory windows of the root above its requester.
static void __TestGatherDomainWindows(void)
{
    static const struct PciAddressWindow firstRoot[2] = {
        { .Space = PciAddressMemory32, .BusBase = 0x10000000, .PhysicalBase = 0x10000000, .Length = 0x1000000 },
        { .Space = PciAddressMemory64, .Attributes = PCI_WINDOW_PREFETCHABLE, .BusBase = 0x8000000000ULL,
          .PhysicalBase = 0x8000000000ULL, .Length = 0x100000000ULL }
    };
    // The second root uses the same bus addresses at other CPU addresses.
    static const struct PciAddressWindow secondRoot[1] = {
        { .Space = PciAddressMemory32, .BusBase = 0x10000000, .PhysicalBase = 0x50000000, .Length = 0x1000000 }
    };
    static const struct PciAddressWindow noWindow = { 0 };
    DmDmaDescription_t      routes[3];
    OSDmaDomainParameters_t parameters;
    unsigned int            errors;
    unsigned int            warnings;

    memset(routes, 0, sizeof(routes));
    for (unsigned int i = 0; i < 3; i++) {
        routes[i] = (DmDmaDescription_t) { .HostId = 1, .RouteKind = DmDmaRouteKindTranslated,
            .CachePolicy = DmDmaCacheCoherent, .Segment = i == 2 ? 3 : 2, .RequesterId = 0x0100 + i * 8,
            .RootBus = 1, .PathLength = 1, .Path = { (uint8_t)(i * 8) } };
    }
    routes[0].RootWindowCount = 2;
    memcpy(routes[0].RootWindows, firstRoot, sizeof(firstRoot));
    routes[1].RootWindowCount = 2;
    memcpy(routes[1].RootWindows, firstRoot, sizeof(firstRoot));
    routes[2].RootWindowCount = 1;
    memcpy(routes[2].RootWindows, secondRoot, sizeof(secondRoot));

    // One requester below one root.
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[0], 1, &parameters) == OS_EOK);
    assert(parameters.WindowCount == 2 && !memcmp(parameters.Windows, firstRoot, sizeof(firstRoot)));
    assert(!memcmp(&parameters.Windows[2], &noWindow, sizeof(noWindow)));

    // Two requesters below the same root: its windows are listed once.
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[0], 2, &parameters) == OS_EOK);
    assert(parameters.WindowCount == 2 && !memcmp(parameters.Windows, firstRoot, sizeof(firstRoot)));
    assert(!memcmp(&parameters.Windows[2], &noWindow, sizeof(noWindow)));

    // Requesters below two roots: the windows of both, even where the bus
    // addresses are the same.
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[1], 2, &parameters) == OS_EOK);
    assert(parameters.WindowCount == 3 && !memcmp(parameters.Windows, firstRoot, sizeof(firstRoot)));
    assert(!memcmp(&parameters.Windows[2], &secondRoot[0], sizeof(secondRoot[0])));
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[0], 3, &parameters) == OS_EOK);
    assert(parameters.WindowCount == 3 && !memcmp(&parameters.Windows[2], &secondRoot[0], sizeof(secondRoot[0])));

    // A root without memory windows adds nothing.
    routes[2].RootWindowCount = 0;
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[2], 1, &parameters) == OS_EOK);
    assert(parameters.WindowCount == 0 && !memcmp(&parameters.Windows[0], &noWindow, sizeof(noWindow)));
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[1], 2, &parameters) == OS_EOK);
    assert(parameters.WindowCount == 2 && !memcmp(parameters.Windows, firstRoot, sizeof(firstRoot)));

    // More different windows than one request holds. Nothing is passed on in
    // parts, and one warning says why.
    for (unsigned int i = 0; i < 3; i++) {
        routes[i].RootWindowCount = DM_DMA_MAX_ROOT_WINDOWS;
        for (unsigned int j = 0; j < DM_DMA_MAX_ROOT_WINDOWS; j++) {
            routes[i].RootWindows[j] = firstRoot[0];
            routes[i].RootWindows[j].BusBase += (i * DM_DMA_MAX_ROOT_WINDOWS + j) * 0x1000000ULL;
        }
    }
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[0], 2, &parameters) == OS_EOK);
    assert(parameters.WindowCount == DMA_DOMAIN_MAX_WINDOWS);
    memset(&parameters, 0, sizeof(parameters));
    warnings = g_warnings;
    assert(DmDmaGatherDomainWindows(&routes[0], 3, &parameters) == OS_ENOTSUPPORTED);
    assert(g_warnings == warnings + 1 && strstr(g_lastWarning, "more than 32 memory windows") != NULL);
    assert(parameters.WindowCount == 0);
    for (unsigned int i = 0; i < DMA_DOMAIN_MAX_WINDOWS; i++) {
        assert(!memcmp(&parameters.Windows[i], &noWindow, sizeof(noWindow)));
    }

    // Routes that cannot be gathered, and a request that already has windows.
    errors = g_errors;
    routes[0].RouteKind = DmDmaRouteKindDirect;
    memset(&parameters, 0, sizeof(parameters));
    assert(DmDmaGatherDomainWindows(&routes[0], 1, &parameters) == OS_EINVALPARAMS);
    routes[0].RouteKind = DmDmaRouteKindTranslated;
    routes[0].RootWindowCount = DM_DMA_MAX_ROOT_WINDOWS + 1;
    assert(DmDmaGatherDomainWindows(&routes[0], 1, &parameters) == OS_EINVALPARAMS);
    parameters.WindowCount = 1;
    assert(DmDmaGatherDomainWindows(&routes[1], 1, &parameters) == OS_EINVALPARAMS);
    assert(g_errors == errors + 3);

    // A saved route is checked before the kernel is called. Only a translated
    // route carries root windows, and no more than DM_DMA_MAX_ROOT_WINDOWS.
    routes[0].RootWindowCount = 2;
    assert(__DmaDescriptionIsValid(&routes[0]));
    routes[0].RootWindowCount = DM_DMA_MAX_ROOT_WINDOWS + 1;
    assert(!__DmaDescriptionIsValid(&routes[0]));
    routes[0] = (DmDmaDescription_t) { .HostId = 1, .CachePolicy = DmDmaCacheCoherent,
        .Map = { .Count = 1, .Ranges = {{ .Length = 0x1000 }} } };
    assert(__DmaDescriptionIsValid(&routes[0]));
    routes[0].RootWindowCount = 1;
    assert(!__DmaDescriptionIsValid(&routes[0]));
}

// A translated route answers DMA_CONTEXT_TRANSLATED with its binding. A
// changed requester ID at the next bind blocks the route.
static void __TestTranslatedBinding(MSContextSecurity_t* service, MSContextSecurity_t* driver)
{
    OSDmaBindingResult_t result = { 0 };
    uint64_t principal = driver->GlobalHandleID;
    uint32_t flags = 0;
    DmDmaAttachment_t* entry;

    __SetTranslatedRoutes();
    g_testDevices[1].State = DmDeviceNoDriver;
    g_testDevices[4].DriverId = 99;
    g_testDevices[4].DriverPrincipal = principal;
    assert(DmDmaRegisterDevice(4) == OS_EOK);
    entry = __FindDmaDevice(4);
    assert(DmDmaBind(principal, 4, 1, &result, &flags) == OS_EOK);
    assert(flags == DMA_CONTEXT_TRANSLATED && entry->Binding.Lease != NULL);

    g_current = driver;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    g_testRoutes[4].RequesterId++;
    assert(DmDmaBind(principal, 4, 2, &result, &flags) == OS_ECANCELLED);
    assert(entry->RouteState == DmDmaRouteChanged && entry->Binding.Lease == NULL);
    g_testRoutes[4].RequesterId--;
    __RemoveTestDevice(4);
    g_testDevices[1].State = DmDeviceRemoving;
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

static oserr_t __StopHost(void* context)
{
    DmDevice_t* root = &g_testDevices[1];
    (void)context;
    assert(g_dmDmaLock.references == 1 && g_dmDevicesLock.references == 0);
    assert(root->State == DmDeviceRemoving && root->ActiveRequests == 1);
    assert(g_dmDmaState.Hosts->State != DmDmaHostReady);
    g_stopCalls++;
    return g_stopStatus;
}

// The caller holds g_dmDmaLock. Repeat a stop event after a recovery stage to
// check that it preserves the ticket, completed callbacks and deferred lease.
static void __ReplayStopEvent(DmDmaAttachment_t* entry, const OSDmaStopTicket_t* ticket)
{
    MutexLock(&g_manager->Lock);
    DMAAttachmentQueueEventLocked(g_manager, __FindTestAttachment(g_manager, entry->Id.Value),
                                  entry->Binding.Result.Generation, ticket->Epoch, DMA_ATTACHMENT_STOP_REQUIRED);
    MutexUnlock(&g_manager->Lock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
}

static void __TestRecovery(MSContextSecurity_t* service, MSContextSecurity_t* driver)
{
    static const DmDeviceBusOperations_t rootOperations = { .StopDma = __StopHost };
    OSDmaBindParameters_t request = { .Principal = driver->GlobalHandleID, .RequestId = 1 };
    OSDmaStopTicket_t ticket;
    OSDmaAttachmentEvent_t events[DMA_MANAGER_MAX_EVENTS];
    uint32_t eventCount;
    DmDmaAttachment_t* entry;
    DmDmaHost_t* host;
    unsigned int i;
    unsigned int calls;
    unsigned int releases = __LeasesReleased();
    uint64_t oldGeneration;

    for (i = 2; i < 4; i++) {
        g_testDevices[i].State = DmDeviceNoDriver;
        g_testDevices[i].DriverPrincipal = driver->GlobalHandleID;
        g_testDevices[i].DriverId = 99;
        g_testRoutes[i].AddressLimit = 0x2fff;
        g_testRoutes[i].Map.Ranges[0].DeviceBase = 0x2000;
        assert(DmDmaRegisterDevice(i) == OS_EOK);
    }
    g_testDevices[1].Bus.Operations = &rootOperations;
    entry = __FindDmaDevice(2);
    host = entry->Host;
    request.Attachment = entry->Id.Value;
    assert(DmDevicePrepareDmaForPrincipal(2, driver->GlobalHandleID, &entry->Binding.Lease) == OS_EOK);
    assert(DMAAttachmentBind(g_dmDmaState.Manager, &request, &entry->Binding.Result) == OS_EOK);
    entry->Binding.RequestId = 1;
    entry->Binding.Principal = request.Principal;
    oldGeneration = entry->Binding.Result.Generation;
    g_current = driver;
    assert(DestroyHandle(entry->Binding.Result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(entry->Binding.Lease == NULL && entry->Binding.Result.Generation == 0);
    assert(entry->Binding.RequestId == 1 && __LeasesReleased() == releases + 1);

    request.RequestId = 2;
    assert(DmDevicePrepareDmaForPrincipal(2, driver->GlobalHandleID, &entry->Binding.Lease) == OS_EOK);
    assert(DMAAttachmentBind(g_dmDmaState.Manager, &request, &entry->Binding.Result) == OS_EOK);
    entry->Binding.RequestId = 2;
    // Replayed idle from the old generation must not release the new lease.
    MutexLock(&g_manager->Lock);
    DMAAttachmentQueueEventLocked(g_manager, __FindTestAttachment(g_manager, request.Attachment),
                                  oldGeneration, 0, DMA_ATTACHMENT_IDLE);
    MutexUnlock(&g_manager->Lock);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK && entry->Binding.Lease != NULL);
    usched_mtx_unlock(&g_dmDmaLock);

    assert(DMAAttachmentPrepareStop(g_dmDmaState.Manager, &entry->Id, &ticket) == OS_EOK);
    // Deliver the idle peer's generation-zero event on its own. It must block
    // the host even though the peer has never had a binding or active lease.
    assert(DMAManagerReadEvents(g_dmDmaState.Manager, events, DMA_MANAGER_MAX_EVENTS, &eventCount) == OS_EOK);
    assert(eventCount == 2);
    MutexLock(&g_manager->Lock);
    DMAAttachmentQueueEventLocked(g_manager, __FindTestAttachment(g_manager, __FindDmaDevice(3)->Id.Value),
                                  0, ticket.Epoch, DMA_ATTACHMENT_STOP_REQUIRED);
    MutexUnlock(&g_manager->Lock);
    // Drop the driver grant before stop succeeds. Native IDLE may now share a
    // batch with the idle peer's stop event, but the bus lease must stay pinned
    // until the trusted callback and kernel confirmation both finish.
    g_current = driver;
    assert(DestroyHandle(entry->Binding.Result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    g_stopStatus = OS_ENOTSUPPORTED;
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK && host->State == DmDmaHostStopPending);
    // A failed ticket copy must retry preparation before calling the bus.
    g_failCopy = 1;
    __ProcessDmaStops(&g_testTime);
    g_failCopy = -1;
    assert(host->State == DmDmaHostStopPending && host->Ticket.Epoch == 0);
    assert(g_stopCalls == 0 && g_completeCalls == 0 && entry->Binding.Lease != NULL);
    assert(host->RetryDelay == 1000);
    __ReplayStopEvent(entry, &ticket);
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 0 && g_completeCalls == 0);
    g_testTime.Seconds++;
    __ProcessDmaStops(&g_testTime);
    assert(host->State == DmDmaHostStopUnsupported && g_completeCalls == 0);
    assert(host->Ticket.Epoch == ticket.Epoch && g_stopCalls == 1);
    __ReplayStopEvent(entry, &ticket);
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 1 && entry->Binding.Lease != NULL);

    // Permit the fake callback for the remaining fault cases and fixture
    // teardown. Production never leaves StopUnsupported or unblocks this host.
    host->State = DmDmaHostStopPrepared;
    host->RetryDelay = 0;
    g_stopStatus = OS_EBUSY;
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 2 && g_completeCalls == 0 && host->RetryDelay == 1000);
    assert(host->State == DmDmaHostStopPrepared && host->Ticket.Epoch == ticket.Epoch);
    __ReplayStopEvent(entry, &ticket);
    calls = g_stopCalls;
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == calls);
    g_testTime.Seconds++;
    g_stopStatus = OS_EOK;
    g_completeStatus = OS_EBUSY;
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 3 && g_completeCalls == 1 && host->State == DmDmaHostHardwareStopped);
    // The failed stop before it waited a second, so the busy answer doubles that.
    assert(host->RetryDelay == 2000 && host->Ticket.Epoch == ticket.Epoch);
    __ReplayStopEvent(entry, &ticket);
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 3 && g_completeCalls == 1 && entry->Binding.Lease != NULL);
    g_testTime.Seconds += 2;
    g_completeStatus = OS_EOK;
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 3 && g_completeCalls == 2 && host->State == DmDmaHostStopped);
    assert(entry->Binding.Lease == NULL && host->RetryDelay == 0);
    __ReplayStopEvent(entry, &ticket);
    __ProcessDmaStops(&g_testTime);
    assert(g_stopCalls == 3 && g_completeCalls == 2);
    g_testDevices[1].State = DmDeviceNoDriver;
    assert(!__DmaHostCanStart(host));
    g_testDevices[1].State = DmDeviceRemoving;
    usched_mtx_unlock(&g_dmDmaLock);

    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK && entry->Binding.Lease == NULL);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(__LeasesReleased() == releases + 2 && g_testDevices[1].ActiveRequests == 0);
    for (i = 2; i < 4; i++) {
        g_testDevices[i].State = DmDeviceRemoving;
        assert(DmDmaRemoveDevice(i) == OS_EOK);
    }
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

// The caller holds g_dmDmaLock. The kernel answers the next attempt to complete
// the stop with status. Check that the attempt comes at RetryAt and not before,
// that the next one is delay milliseconds later, and that it logs the expected
// warning, or none when warning is NULL.
static void __CheckStopAttempt(DmDmaHost_t* host, oserr_t status, unsigned int delay, const char* warning)
{
    OSTimestamp_t length;
    unsigned int  calls = g_completeCalls;
    unsigned int  warnings = g_warnings;

    g_completeStatus = status;
    if (host->RetryDelay != 0) {
        g_testTime = host->RetryAt;
        OSTimestampAddNsec(&g_testTime, &g_testTime, -1);
        __ProcessDmaStops(&g_testTime);
        assert(g_completeCalls == calls && g_warnings == warnings);
        g_testTime = host->RetryAt;
    }
    __ProcessDmaStops(&g_testTime);
    assert(g_completeCalls == calls + 1 && host->State == DmDmaHostHardwareStopped);

    OSTimestampSubtract(&length, &host->RetryAt, &g_testTime);
    assert(length.Seconds == delay / 1000 && length.Nanoseconds == (int64_t)(delay % 1000) * 1000000);
    assert(host->RetryDelay == delay);
    if (warning == NULL) {
        assert(g_warnings == warnings);
    } else {
        assert(g_warnings == warnings + 1 && strstr(g_lastWarning, warning) != NULL);
    }
}

// The start of a stop whose hardware is stopped and that nothing has tried to
// complete yet.
static void __BeginStopAttempts(DmDmaHost_t* host)
{
    host->State = DmDmaHostHardwareStopped;
    host->RetryAt = (OSTimestamp_t) { 0 };
    host->RetryDelay = 0;
}

// How long deviced waits before it asks the kernel again to complete a stop. A
// busy answer starts at 10 ms and any other failure at one second. The delay
// doubles, never gets shorter and ends at 30 seconds. A busy stop is a warning
// once the delay has reached one second.
static void __TestStopRetryDelays(void)
{
    static const unsigned int busyDelays[] = {
        10, 20, 40, 80, 160, 320, 640, 1280, 2560, 5120, 10240, 20480, 30000, 30000
    };
    static const unsigned int failureDelays[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000 };
    static const char* const  busy = "stop is still busy";
    static const char* const  failed = "complete stop failed";
    DmDmaHost_t*              host;
    unsigned int              i;

    g_testDevices[2].State = DmDeviceNoDriver;
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    host = __FindDmaDevice(2)->Host;
    g_stopStatus = OS_EOK;
    usched_mtx_lock(&g_dmDmaLock);

    __BeginStopAttempts(host);
    for (i = 0; i < sizeof(busyDelays) / sizeof(busyDelays[0]); i++) {
        __CheckStopAttempt(host, OS_EBUSY, busyDelays[i], busyDelays[i] < 1000 ? NULL : busy);
    }

    __BeginStopAttempts(host);
    for (i = 0; i < sizeof(failureDelays) / sizeof(failureDelays[0]); i++) {
        __CheckStopAttempt(host, OS_EUNKNOWN, failureDelays[i], failed);
    }

    // A failure after busy answers waits as long as a first failure. A busy
    // answer after a failure keeps the longer delay.
    __BeginStopAttempts(host);
    __CheckStopAttempt(host, OS_EBUSY, 10, NULL);
    __CheckStopAttempt(host, OS_EBUSY, 20, NULL);
    __CheckStopAttempt(host, OS_EUNKNOWN, 1000, failed);
    __CheckStopAttempt(host, OS_EBUSY, 2000, busy);
    __CheckStopAttempt(host, OS_EUNKNOWN, 4000, failed);

    // A failure after a stop that was busy for long doubles the delay as well.
    __BeginStopAttempts(host);
    for (i = 0; i < 8; i++) {
        __CheckStopAttempt(host, OS_EBUSY, busyDelays[i], busyDelays[i] < 1000 ? NULL : busy);
    }
    __CheckStopAttempt(host, OS_EUNKNOWN, 2560, failed);

    host->State = DmDmaHostReady;
    usched_mtx_unlock(&g_dmDmaLock);
    g_completeStatus = OS_EOK;
    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
}

// The lengths of the sleeps of the recovery job, in milliseconds, while the
// kernel reports an event at every wakeup and is busy for the first eight
// attempts. The job sleeps one second after an event, or until the next attempt
// when that is earlier. The last entry is the sleep after the stop is complete.
static const unsigned int g_busyStopSleeps[] = { 10, 20, 40, 80, 160, 320, 640, 1000, 280, 1000 };
#define TEST_BUSY_STOP_SLEEPS (sizeof(g_busyStopSleeps) / sizeof(g_busyStopSleeps[0]))
#define TEST_BUSY_ATTEMPTS    8
static unsigned int g_busyStopSleepCount;

static void __QueueStopEvent(void)
{
    DMAAttachment_t* native = __FindTestAttachment(g_manager, __FindDmaDevice(2)->Id.Value);

    MutexLock(&g_manager->Lock);
    DMAAttachmentQueueEventLocked(g_manager, native, 0, native->RecoveryGroup->Stop.Round,
                                  DMA_ATTACHMENT_STOP_REQUIRED);
    MutexUnlock(&g_manager->Lock);
}

static void __CheckBusyStopSleep(unsigned int milliseconds)
{
    assert(g_busyStopSleepCount < TEST_BUSY_STOP_SLEEPS);
    assert(milliseconds == g_busyStopSleeps[g_busyStopSleepCount]);
    g_busyStopSleepCount++;
    if (g_completeCalls == TEST_BUSY_ATTEMPTS) {
        g_completeStatus = OS_EOK;
    }
    if (g_busyStopSleepCount == TEST_BUSY_STOP_SLEEPS) {
        // The job ends when it finds the manager gone.
        g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
        return;
    }
    __QueueStopEvent();
}

// The recovery job sleeps after it has read an event, as the kernel may hand out
// the same event again. That sleep must not hold back the next attempt.
static void __TestBusyStopSleeps(void)
{
    DmDmaHost_t* host;
    unsigned int stops = g_stopCalls;
    unsigned int warnings = g_warnings;

    g_testDevices[2].State = DmDeviceNoDriver;
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    host = __FindDmaDevice(2)->Host;
    g_stopStatus = OS_EOK;
    g_completeStatus = OS_EBUSY;
    g_completeCalls = 0;
    g_busyStopSleepCount = 0;
    g_sleepHook = __CheckBusyStopSleep;
    __QueueStopEvent();
    __DmaRecoveryJob(NULL, NULL);
    g_sleepHook = NULL;
    g_dmDmaState.ManagerState = DmDmaManagerReady;

    assert(g_busyStopSleepCount == TEST_BUSY_STOP_SLEEPS);
    assert(g_stopCalls == stops + 1 && g_completeCalls == TEST_BUSY_ATTEMPTS + 1);
    assert(host->State == DmDmaHostStopped && host->RetryDelay == 0);
    assert(g_warnings == warnings + 1 && strstr(g_lastWarning, "stop is still busy, next attempt in 1280 ms") != NULL);
    g_testDevices[2].State = DmDeviceRemoving;
    assert(DmDmaRemoveDevice(2) == OS_EOK);
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

/*
 * The recovery groups of PCI functions. A PCI function without a function group
 * (__SetGroup) reports itself as its DMA host (__PciDescribeDma in
 * bus/pci/device.c), so it is a kernel recovery group of its own, and its bus
 * stops it by turning its bus mastering off (__PciStopDma). The children of the
 * RP1 report the RP1 function as their host (__Rp1BusDescribeDma in
 * bus/rp1/child.c), and that function cannot be stopped. The functions here are
 * modelled with test bus operations. The real PCI code is tested in
 * testing/firmware/device_provider_test.c and the real RP1 host in
 * testing/firmware/rp1_serial_test.c.
 */

// Bus master enable and memory decoding in the PCI command register.
#define TEST_COMMAND_BUSMASTER 0x4
#define TEST_COMMAND_MEMORY    0x2

// The command register of each modelled function. A stuck register keeps its
// bus master bit when it is written. A function with a handler is served by
// deviced itself, as the RP1 function is, and refuses the stop.
static uint16_t     g_commandRegisters[TEST_DEVICE_COUNT];
static bool         g_commandStuck[TEST_DEVICE_COUNT];
static bool         g_functionHandler[TEST_DEVICE_COUNT];
static unsigned int g_functionStops[TEST_DEVICE_COUNT];

// The binding and the address space of the DMA context that a driver opened
// on its binding (__BindWithContext).
static DMABinding_t*             g_contextBindings[TEST_DEVICE_COUNT];
static DMABindingContextConfig_t g_contextConfigs[TEST_DEVICE_COUNT];

// Clears the bus master bit of one modelled function and reads it back.
static oserr_t __StopCommandRegister(uuid_t device)
{
    if (!g_commandStuck[device]) {
        g_commandRegisters[device] &= (uint16_t)~TEST_COMMAND_BUSMASTER;
    }
    return (g_commandRegisters[device] & TEST_COMMAND_BUSMASTER) ? OS_EDEVFAULT : OS_EOK;
}

// StopDma of a modelled function, as __PciStopDma does it: refuse a function
// with a handler, clear the bus master bit of the function and of the other
// members of its group, read each back, and answer OS_EOK only when all read
// clear. DMA recovery calls it with the DMA lock held.
static oserr_t __StopFunction(void* context)
{
    unsigned int              index = (unsigned int)(uintptr_t)context;
    const DmDmaDescription_t* route = &g_testRoutes[index];
    oserr_t                   status;

    assert(g_dmDmaLock.references == 1 && g_dmDevicesLock.references == 0);
    assert(index < TEST_DEVICE_COUNT && g_testDevices[index].ActiveRequests != 0);
    g_stopCalls++;
    g_functionStops[index]++;
    if (g_functionHandler[index]) {
        return OS_ENOTSUPPORTED;
    }

    status = __StopCommandRegister(index);
    for (uint32_t i = 0; i < route->OtherMemberCount; i++) {
        if (__StopCommandRegister(route->OtherMembers[i].DeviceId) != OS_EOK) {
            status = OS_EDEVFAULT;
        }
    }
    return status;
}
static const DmDeviceBusOperations_t g_functionOperations = {
    .DescribeDma = __Describe, .PrepareDma = __Prepare, .StopDma = __StopFunction
};

// Registers device as a modelled PCI function whose DMA host is host, with
// bus mastering and memory decoding on, bound to the driver with principal.
static void __SetFunction(uuid_t device, uuid_t host, uint64_t principal)
{
    g_testDescriptions[device].Id = device;
    g_testDevices[device].Device = &g_testDescriptions[device];
    g_testDevices[device].Bus.Operations = &g_functionOperations;
    g_testDevices[device].Bus.Context = (void*)(uintptr_t)device;
    g_testDevices[device].State = DmDeviceNoDriver;
    g_testDevices[device].DriverId = 99;
    g_testDevices[device].DriverPrincipal = principal;
    g_testRoutes[device] = (DmDmaDescription_t) {
        .HostId = host, .AddressLimit = 0x2fff, .CachePolicy = DmDmaCacheNonCoherent,
        .Map = { .Count = 1, .Ranges = {{ .PhysicalBase = 0x1000, .DeviceBase = 0x2000, .Length = 0x1000 }} }
    };
    g_commandRegisters[device] = TEST_COMMAND_BUSMASTER | TEST_COMMAND_MEMORY;
    g_commandStuck[device] = false;
    g_functionHandler[device] = false;
    g_functionStops[device] = 0;
}

// Binds device for its driver and opens a DMA context on the binding, as the
// driver does before it starts DMA. With a context open, the close of the
// binding handle makes the kernel block the recovery group of the device and
// ask deviced to stop it. The binding must come with the given flags.
static OSDmaBindingResult_t __BindRouteWithContext(MSContextSecurity_t* service, MSContextSecurity_t* owner,
                                                   uuid_t device, uint64_t requestId, uint32_t expectedFlags)
{
    OSDmaBoundOpenParameters_t open;
    OSDmaBindingResult_t       result = { 0 };
    uint32_t                   flags = UINT32_MAX;

    assert(DmDmaBind(owner->GlobalHandleID, device, requestId, &result, &flags) == OS_EOK && flags == expectedFlags);
    open = (OSDmaBoundOpenParameters_t) { .Generation = result.Generation, .AddressLimit = UINT64_MAX };
    g_current = owner;
    assert(DMABindingAttachContext(result.Handle, &open, &g_testContexts[device], &g_testContextOps,
                                   &g_contextBindings[device], &g_contextConfigs[device]) == OS_EOK);
    assert(DMABindingPublishContext(g_contextBindings[device]) == OS_EOK);
    g_current = service;
    return result;
}

// The same for a direct route, whose binding has no flags.
static OSDmaBindingResult_t __BindWithContext(MSContextSecurity_t* service, MSContextSecurity_t* owner,
                                              uuid_t device, uint64_t requestId)
{ return __BindRouteWithContext(service, owner, device, requestId, 0); }

// The process of the driver releases its SHM context, as it does when it
// ends: the context gives up its address space and leaves the binding.
static void __CloseContext(uuid_t device)
{
    DMAAddressSpaceRelease(&g_contextConfigs[device].AddressSpace);
    DMABindingDetachContext(&g_contextBindings[device], &g_testContexts[device]);
    assert(g_contextBindings[device] == NULL);
}

// The process of the driver ends with DMA open: the kernel closes its binding
// handle while the context is still open, which blocks the recovery group,
// and then the context goes.
static void __EndDriver(MSContextSecurity_t* service, MSContextSecurity_t* owner, uuid_t device,
                        const OSDmaBindingResult_t* binding)
{
    g_current = owner;
    assert(DestroyHandle(binding->Handle) == OS_EOK);
    g_current = service;
    __CloseContext(device);
    __Drain();
}

// The driver stops its DMA in order: it closes its context first and its
// binding handle after that, so its recovery group stays live.
static void __CloseDriver(MSContextSecurity_t* service, MSContextSecurity_t* owner, uuid_t device,
                          const OSDmaBindingResult_t* binding)
{
    __CloseContext(device);
    g_current = owner;
    assert(DestroyHandle(binding->Handle) == OS_EOK);
    g_current = service;
    __Drain();
}

// Whether the driver of device may still do DMA: deviced's binding check
// passes and the kernel lets the binding start a DMA operation.
static oserr_t __DmaOperation(uuid_t device, uint64_t principal)
{
    oserr_t                  status;
    enum DMABindingStopState stopped = DMABindingStopConfirmed;

    usched_mtx_lock(&g_dmDmaLock);
    status = DmDmaCheckControlLocked(device, principal);
    usched_mtx_unlock(&g_dmDmaLock);
    if (status != OS_EOK) {
        return status;
    }

    status = DMABindingBeginOperation(g_contextBindings[device], DMABindingOperationStart, &stopped);
    if (status == OS_EOK) {
        assert(stopped == DMABindingStopNone);
        DMABindingEndOperation(g_contextBindings[device]);
    }
    return status;
}

static DMARecoveryGroup_t* __KernelGroup(uuid_t device)
{
    return __FindTestAttachment(g_manager, __FindDmaDevice(device)->Id.Value)->RecoveryGroup;
}

// (a) Two functions of one PCI host, each its own recovery group, both bound
// with a DMA context open. The driver of the first ends. Only its group is
// blocked and stopped: the bus mastering of the first function goes off, the
// kernel cleans the group, and the lease of the ended driver is released only
// after that. The second function keeps its binding and its DMA all along.
// The stopped function refuses every later bind.
static void __TestFunctionGroups(MSContextSecurity_t* service, MSContextSecurity_t* driver,
                                 MSContextSecurity_t* next, MSContextSecurity_t* other)
{
    OSDmaBindingResult_t firstBinding;
    OSDmaBindingResult_t secondBinding;
    OSDmaBindingResult_t result = { 0 };
    DmDmaAttachment_t*   first;
    DmDmaAttachment_t*   second;
    uint64_t             principal = driver->GlobalHandleID;
    uint64_t             otherPrincipal = other->GlobalHandleID;
    uint32_t             flags = 0;
    unsigned int         releases;
    unsigned int         revokes;

    __SetFunction(TEST_FIRST_FUNCTION, TEST_FIRST_FUNCTION, principal);
    __SetFunction(TEST_SECOND_FUNCTION, TEST_SECOND_FUNCTION, otherPrincipal);
    assert(DmDmaRegisterDevice(TEST_FIRST_FUNCTION) == OS_EOK);
    assert(DmDmaRegisterDevice(TEST_SECOND_FUNCTION) == OS_EOK);
    first = __FindDmaDevice(TEST_FIRST_FUNCTION);
    second = __FindDmaDevice(TEST_SECOND_FUNCTION);
    assert(first->Host != second->Host);
    assert(first->Host->Device == TEST_FIRST_FUNCTION && second->Host->Device == TEST_SECOND_FUNCTION);
    assert(__KernelGroup(TEST_FIRST_FUNCTION) != __KernelGroup(TEST_SECOND_FUNCTION));

    firstBinding = __BindWithContext(service, driver, TEST_FIRST_FUNCTION, 1);
    secondBinding = __BindWithContext(service, other, TEST_SECOND_FUNCTION, 1);
    assert(__DmaOperation(TEST_FIRST_FUNCTION, principal) == OS_EOK);
    assert(__DmaOperation(TEST_SECOND_FUNCTION, otherPrincipal) == OS_EOK);
    releases = __LeasesReleased();
    revokes = g_contextRevokes;

    // The driver of the first function ends. Its whole process goes at once,
    // so the idle event of its binding is read together with the stop event.
    g_testDevices[TEST_FIRST_FUNCTION].State = DmDeviceDriverEnded;
    __EndDriver(service, driver, TEST_FIRST_FUNCTION, &firstBinding);
    assert(g_contextRevokes == revokes + 1);
    assert(__KernelGroup(TEST_FIRST_FUNCTION)->Access.State == DMARecoveryBlocked);
    assert(__KernelGroup(TEST_SECOND_FUNCTION)->Access.State == DMARecoveryLive);

    // The cleanup waits: the lease stays until the stop has completed.
    assert(DmDmaForgetDriver(TEST_FIRST_FUNCTION, principal) == OS_EBUSY);
    assert(first->Host->State == DmDmaHostStopPending && first->Binding.Idle);
    assert(first->Binding.Lease != NULL && __LeasesReleased() == releases);
    assert(second->Host->State == DmDmaHostReady && second->Binding.Lease != NULL);
    assert(__DmaOperation(TEST_SECOND_FUNCTION, otherPrincipal) == OS_EOK);

    // A bus master bit that stays set is a failed stop. It is tried again
    // later, and the lease stays meanwhile.
    g_commandStuck[TEST_FIRST_FUNCTION] = true;
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(g_functionStops[TEST_FIRST_FUNCTION] == 1 && first->Host->State == DmDmaHostStopPrepared);
    assert(first->Host->RetryDelay == 1000 && strstr(g_lastWarning, "host 6 physical stop failed") != NULL);
    assert(first->Binding.Lease != NULL && __LeasesReleased() == releases);
    assert(DmDmaForgetDriver(TEST_FIRST_FUNCTION, principal) == OS_EBUSY);
    assert(__KernelGroup(TEST_FIRST_FUNCTION)->Access.State == DMARecoveryBlocked);

    // The next try turns the bus mastering off. The kernel cleans the group,
    // and only then is the lease released.
    g_commandStuck[TEST_FIRST_FUNCTION] = false;
    g_testTime.Seconds++;
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(g_functionStops[TEST_FIRST_FUNCTION] == 2 && first->Host->State == DmDmaHostStopped);
    assert(g_commandRegisters[TEST_FIRST_FUNCTION] == TEST_COMMAND_MEMORY);
    assert(__KernelGroup(TEST_FIRST_FUNCTION)->Access.State == DMARecoveryStopCleaned);
    // The context of the ended driver was gone already, so the kernel had
    // none left to clean.
    assert(g_contextStops == 0 && g_contextReferences == 0);
    assert(first->Binding.Lease == NULL && __LeasesReleased() == releases + 1);
    assert(first->Binding.Principal == principal);
    assert(DmDmaForgetDriver(TEST_FIRST_FUNCTION, principal) == OS_EOK);
    assert(first->Binding.Principal == 0 && first->Binding.RequestId == 0);

    // The second function was never stopped and keeps its DMA.
    assert(g_functionStops[TEST_SECOND_FUNCTION] == 0);
    assert(g_commandRegisters[TEST_SECOND_FUNCTION] & TEST_COMMAND_BUSMASTER);
    assert(second->Host->State == DmDmaHostReady && second->Binding.Lease != NULL);
    assert(__KernelGroup(TEST_SECOND_FUNCTION)->Access.State == DMARecoveryLive);
    assert(__DmaOperation(TEST_SECOND_FUNCTION, otherPrincipal) == OS_EOK);

    // The first function gets the next driver. The function may still hold
    // the programming of the driver that ended, so it stays stopped.
    g_testDevices[TEST_FIRST_FUNCTION].State = DmDeviceNoDriver;
    g_testDevices[TEST_FIRST_FUNCTION].DriverPrincipal = next->GlobalHandleID;
    assert(DmDmaBind(next->GlobalHandleID, TEST_FIRST_FUNCTION, 1, &result, &flags) == OS_ECANCELLED);
    assert(DmDmaBeginHostStart(TEST_FIRST_FUNCTION) == OS_ECANCELLED);
    assert(first->Binding.Lease == NULL && first->Host->State == DmDmaHostStopped);
    assert(DmDmaBeginHostStart(TEST_SECOND_FUNCTION) == OS_EOK);
    DmDmaEndHostStart();

    __CloseDriver(service, other, TEST_SECOND_FUNCTION, &secondBinding);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(second->Binding.Lease == NULL && __LeasesReleased() == releases + 2);
    __RemoveTestDevice(TEST_FIRST_FUNCTION);
    __RemoveTestDevice(TEST_SECOND_FUNCTION);
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL && g_contextReferences == 0);
}

// (c) Two RP1 children name the RP1 function as their DMA host, so they are
// one recovery group, and a function elsewhere on the same PCI host is a
// group of its own. The driver of a child ends with DMA open. The RP1
// function cannot be stopped, so its group keeps the leases and blocks only
// the RP1 children. The other function keeps its DMA.
static void __TestRp1Group(MSContextSecurity_t* service, MSContextSecurity_t* driver,
                           MSContextSecurity_t* next, MSContextSecurity_t* other)
{
    OSDmaBindingResult_t childBinding;
    OSDmaBindingResult_t siblingBinding;
    OSDmaBindingResult_t functionBinding;
    OSDmaBindingResult_t result = { 0 };
    DmDmaAttachment_t*   child;
    DmDmaAttachment_t*   sibling;
    DmDmaAttachment_t*   function;
    DmDmaHost_t*         rp1;
    uint64_t             principal = driver->GlobalHandleID;
    uint64_t             nextPrincipal = next->GlobalHandleID;
    uint64_t             otherPrincipal = other->GlobalHandleID;
    uint32_t             flags = 0;
    unsigned int         releases;

    // The RP1 function is a registered device with a handler. It has no DMA
    // binding of its own here.
    __SetFunction(TEST_RP1_FUNCTION, TEST_RP1_FUNCTION, 0);
    g_testDevices[TEST_RP1_FUNCTION].DriverId = UUID_INVALID;
    g_functionHandler[TEST_RP1_FUNCTION] = true;
    __SetFunction(TEST_RP1_FIRST_CHILD, TEST_RP1_FUNCTION, principal);
    __SetFunction(TEST_RP1_SECOND_CHILD, TEST_RP1_FUNCTION, nextPrincipal);
    __SetFunction(TEST_SECOND_FUNCTION, TEST_SECOND_FUNCTION, otherPrincipal);
    assert(DmDmaRegisterDevice(TEST_RP1_FIRST_CHILD) == OS_EOK);
    assert(DmDmaRegisterDevice(TEST_RP1_SECOND_CHILD) == OS_EOK);
    assert(DmDmaRegisterDevice(TEST_SECOND_FUNCTION) == OS_EOK);
    child = __FindDmaDevice(TEST_RP1_FIRST_CHILD);
    sibling = __FindDmaDevice(TEST_RP1_SECOND_CHILD);
    function = __FindDmaDevice(TEST_SECOND_FUNCTION);
    rp1 = child->Host;
    assert(sibling->Host == rp1 && rp1->Device == TEST_RP1_FUNCTION && rp1->Devices == 2);
    assert(function->Host != rp1);
    assert(__KernelGroup(TEST_RP1_FIRST_CHILD) == __KernelGroup(TEST_RP1_SECOND_CHILD));
    assert(__KernelGroup(TEST_RP1_FIRST_CHILD) != __KernelGroup(TEST_SECOND_FUNCTION));

    childBinding = __BindWithContext(service, driver, TEST_RP1_FIRST_CHILD, 1);
    siblingBinding = __BindWithContext(service, next, TEST_RP1_SECOND_CHILD, 1);
    functionBinding = __BindWithContext(service, other, TEST_SECOND_FUNCTION, 1);
    releases = __LeasesReleased();

    // The driver of the first child ends with DMA open. The kernel closes the
    // bindings of both children.
    g_testDevices[TEST_RP1_FIRST_CHILD].State = DmDeviceDriverEnded;
    __EndDriver(service, driver, TEST_RP1_FIRST_CHILD, &childBinding);
    assert(__KernelGroup(TEST_RP1_FIRST_CHILD)->Access.State == DMARecoveryBlocked);
    assert(DmDmaForgetDriver(TEST_RP1_FIRST_CHILD, principal) == OS_EBUSY);
    assert(rp1->State == DmDmaHostStopPending);

    // The stop of the RP1 function is refused. The group keeps its leases,
    // which DMA recovery logs once, and the cleanup is told that waiting
    // cannot help.
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(g_functionStops[TEST_RP1_FUNCTION] == 1 && rp1->State == DmDmaHostStopUnsupported);
    assert(strstr(g_lastWarning, "host 8 cannot stop its hardware; keeping its bus guards") != NULL);
    assert(g_commandRegisters[TEST_RP1_FUNCTION] & TEST_COMMAND_BUSMASTER);
    assert(DmDmaForgetDriver(TEST_RP1_FIRST_CHILD, principal) == OS_ENOTSUPPORTED);
    assert(child->Binding.Lease != NULL && child->Binding.Principal == principal);
    assert(sibling->Binding.Lease != NULL && __LeasesReleased() == releases);
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(g_functionStops[TEST_RP1_FUNCTION] == 1);

    // The other child lost its DMA with the group, and cannot bind again.
    assert(__DmaOperation(TEST_RP1_SECOND_CHILD, nextPrincipal) == OS_ECANCELLED);
    assert(DmDmaBind(nextPrincipal, TEST_RP1_SECOND_CHILD, 2, &result, &flags) == OS_ECANCELLED);
    assert(DmDmaBeginHostStart(TEST_RP1_FUNCTION) == OS_ECANCELLED);

    // The function elsewhere on the PCI host is not touched.
    assert(g_functionStops[TEST_SECOND_FUNCTION] == 0 && function->Host->State == DmDmaHostReady);
    assert(__KernelGroup(TEST_SECOND_FUNCTION)->Access.State == DMARecoveryLive);
    assert(__DmaOperation(TEST_SECOND_FUNCTION, otherPrincipal) == OS_EOK);

    __EndDriver(service, next, TEST_RP1_SECOND_CHILD, &siblingBinding);
    __CloseDriver(service, other, TEST_SECOND_FUNCTION, &functionBinding);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(function->Binding.Lease == NULL && __LeasesReleased() == releases + 1);
    assert(child->Binding.Lease != NULL && sibling->Binding.Lease != NULL);

    // Permit the fake stop for the fixture teardown. Production never leaves
    // StopUnsupported, and keeps the leases until the devices are removed.
    g_functionHandler[TEST_RP1_FUNCTION] = false;
    rp1->State = DmDmaHostStopPrepared;
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(rp1->State == DmDmaHostStopped && child->Binding.Lease == NULL && sibling->Binding.Lease == NULL);
    assert(__LeasesReleased() == releases + 3);
    __RemoveTestDevice(TEST_RP1_FIRST_CHILD);
    __RemoveTestDevice(TEST_RP1_SECOND_CHILD);
    __RemoveTestDevice(TEST_SECOND_FUNCTION);
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL && g_contextReferences == 0);
}

// A device that core/publication.c gave up on has either no record or a record
// whose route was never registered. Its driver is told in both cases that the
// device has no DMA, and the record can be removed.
static void __TestBindWithoutRegisteredRoute(MSContextSecurity_t* driver)
{
    OSDmaBindingResult_t result = { 0 };
    uint32_t             flags = 0;
    uint64_t             principal = driver->GlobalHandleID;

    __SetDirectDevice(TEST_DIRECT_FIRST, TEST_DIRECT_FIRST);
    g_testDevices[TEST_DIRECT_FIRST].DriverId = 99;
    g_testDevices[TEST_DIRECT_FIRST].DriverPrincipal = principal;
    assert(__FindDmaDevice(TEST_DIRECT_FIRST) == NULL);
    assert(DmDmaBind(principal, TEST_DIRECT_FIRST, 1, &result, &flags) == OS_ENOTSUPPORTED);
    assert(DmDmaForgetDriver(TEST_DIRECT_FIRST, principal) == OS_EOK);

    g_testRoutes[TEST_DIRECT_FIRST].Map.Count = 0;
    assert(DmDmaRegisterDevice(TEST_DIRECT_FIRST) == OS_EINVALPARAMS);
    assert(__FindDmaDevice(TEST_DIRECT_FIRST)->Id.Value == 0);
    assert(DmDmaBind(principal, TEST_DIRECT_FIRST, 1, &result, &flags) == OS_ENOTSUPPORTED);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaCheckControlLocked(TEST_DIRECT_FIRST, principal) == OS_ENOTSUPPORTED);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(DmDmaForgetDriver(TEST_DIRECT_FIRST, principal) == OS_EOK);
    __RemoveTestDevice(TEST_DIRECT_FIRST);
    assert(g_dmDmaState.DeviceCount == 0 && g_dmDmaState.Hosts == NULL);
}

// Three devices of a bus that cannot stop DMA: two with a direct route, each its
// own DMA host, and one with a translated route, whose host is the bus. The
// driver of the first ends with DMA open. Its lease stays, since nothing can stop
// its hardware, and it refuses every later bind. The other two keep their DMA.
static void __TestDirectDeviceGroups(MSContextSecurity_t* service, MSContextSecurity_t* driver,
                                     MSContextSecurity_t* next, MSContextSecurity_t* other)
{
    const uuid_t         bus = 1;
    enum DmDeviceState   busState = g_testDevices[bus].State;
    OSDmaBindingResult_t firstBinding;
    OSDmaBindingResult_t secondBinding;
    OSDmaBindingResult_t translatedBinding;
    OSDmaBindingResult_t result = { 0 };
    DmDmaAttachment_t*   first;
    DmDmaAttachment_t*   second;
    DmDmaAttachment_t*   translated;
    uint64_t             principal = driver->GlobalHandleID;
    uint64_t             nextPrincipal = next->GlobalHandleID;
    uint64_t             otherPrincipal = other->GlobalHandleID;
    uint32_t             flags = 0;
    unsigned int         releases;

    __SetDirectDevice(TEST_DIRECT_FIRST, TEST_DIRECT_FIRST);
    __SetDirectDevice(TEST_DIRECT_SECOND, TEST_DIRECT_SECOND);
    __SetDirectDevice(TEST_BUS_TRANSLATED, bus);
    g_testDevices[bus].State = DmDeviceNoDriver;
    g_testRoutes[TEST_BUS_TRANSLATED] = (DmDmaDescription_t) {
        .HostId = bus, .RouteKind = DmDmaRouteKindTranslated, .RequesterKind = DmDmaRequesterDeviceTree,
        .AddressLimit = UINT64_MAX, .CachePolicy = DmDmaCacheCoherent, .RequesterId = 77
    };
    g_testDevices[TEST_DIRECT_FIRST].DriverId = 99;
    g_testDevices[TEST_DIRECT_FIRST].DriverPrincipal = principal;
    g_testDevices[TEST_DIRECT_SECOND].DriverId = 99;
    g_testDevices[TEST_DIRECT_SECOND].DriverPrincipal = nextPrincipal;
    g_testDevices[TEST_BUS_TRANSLATED].DriverId = 99;
    g_testDevices[TEST_BUS_TRANSLATED].DriverPrincipal = otherPrincipal;
    assert(DmDmaRegisterDevice(TEST_DIRECT_FIRST) == OS_EOK);
    assert(DmDmaRegisterDevice(TEST_DIRECT_SECOND) == OS_EOK);
    assert(DmDmaRegisterDevice(TEST_BUS_TRANSLATED) == OS_EOK);
    first = __FindDmaDevice(TEST_DIRECT_FIRST);
    second = __FindDmaDevice(TEST_DIRECT_SECOND);
    translated = __FindDmaDevice(TEST_BUS_TRANSLATED);
    assert(first->Host->Device == TEST_DIRECT_FIRST && second->Host->Device == TEST_DIRECT_SECOND);
    assert(translated->Host->Device == bus);
    assert(__KernelGroup(TEST_DIRECT_FIRST) != __KernelGroup(TEST_DIRECT_SECOND));
    assert(__KernelGroup(TEST_DIRECT_FIRST) != __KernelGroup(TEST_BUS_TRANSLATED));

    firstBinding = __BindWithContext(service, driver, TEST_DIRECT_FIRST, 1);
    secondBinding = __BindWithContext(service, next, TEST_DIRECT_SECOND, 1);
    translatedBinding = __BindRouteWithContext(service, other, TEST_BUS_TRANSLATED, 1, DMA_CONTEXT_TRANSLATED);
    releases = __LeasesReleased();

    g_testDevices[TEST_DIRECT_FIRST].State = DmDeviceDriverEnded;
    __EndDriver(service, driver, TEST_DIRECT_FIRST, &firstBinding);
    assert(__KernelGroup(TEST_DIRECT_FIRST)->Access.State == DMARecoveryBlocked);
    assert(DmDmaForgetDriver(TEST_DIRECT_FIRST, principal) == OS_EBUSY);
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(first->Host->State == DmDmaHostStopUnsupported);
    assert(strstr(g_lastWarning, "host 14 cannot stop its hardware; keeping its bus guards") != NULL);
    assert(DmDmaForgetDriver(TEST_DIRECT_FIRST, principal) == OS_ENOTSUPPORTED);
    assert(first->Binding.Lease != NULL && __LeasesReleased() == releases);
    assert(__KernelGroup(TEST_DIRECT_FIRST)->Access.State == DMARecoveryBlocked);

    // The next driver of the first device gets no DMA.
    g_testDevices[TEST_DIRECT_FIRST].State = DmDeviceNoDriver;
    assert(DmDmaBind(principal, TEST_DIRECT_FIRST, 2, &result, &flags) == OS_ECANCELLED);

    // The other two were not touched. A binding that closes in order gives its
    // lease back, which the devices of a stopped group cannot do.
    assert(second->Host->State == DmDmaHostReady && translated->Host->State == DmDmaHostReady);
    assert(__DmaOperation(TEST_DIRECT_SECOND, nextPrincipal) == OS_EOK);
    assert(__DmaOperation(TEST_BUS_TRANSLATED, otherPrincipal) == OS_EOK);
    __CloseDriver(service, next, TEST_DIRECT_SECOND, &secondBinding);
    __CloseDriver(service, other, TEST_BUS_TRANSLATED, &translatedBinding);
    usched_mtx_lock(&g_dmDmaLock);
    assert(DmDmaDrainEventsLocked() == OS_EOK);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(second->Binding.Lease == NULL && translated->Binding.Lease == NULL);
    assert(first->Binding.Lease != NULL && __LeasesReleased() == releases + 2);

    // Give the device a stop for the teardown of the fixture. Production never
    // leaves StopUnsupported.
    g_testDevices[TEST_DIRECT_FIRST].Bus.Operations = &g_functionOperations;
    g_functionHandler[TEST_DIRECT_FIRST] = false;
    g_commandStuck[TEST_DIRECT_FIRST] = false;
    first->Host->State = DmDmaHostStopPrepared;
    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(first->Host->State == DmDmaHostStopped && first->Binding.Lease == NULL);
    __RemoveTestDevice(TEST_DIRECT_FIRST);
    __RemoveTestDevice(TEST_DIRECT_SECOND);
    __RemoveTestDevice(TEST_BUS_TRANSLATED);
    g_testDevices[bus].State = busState;
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL && g_contextReferences == 0);
}

/*
 * PCI function groups (docs/iommu-patch-5d.md). The functions of one PCI device
 * that ACS does not separate share one domain. Each names the others in its
 * route, and all name the device of the lowest function as their DMA host.
 */

// The functions of the group: 00:1f.0, 00:1f.2 and 00:1f.3 in segment 2.
static const uint32_t g_groupRequesters[TEST_GROUP_COUNT] = { 0x00F8, 0x00FA, 0x00FB };
static const uuid_t   g_groupDevices[TEST_GROUP_COUNT] = { TEST_GROUP_FIRST, TEST_GROUP_SECOND, TEST_GROUP_THIRD };

// Every order of three members.
static const unsigned int g_groupOrders[6][TEST_GROUP_COUNT] = {
    { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 }
};

// Gives the devices the routes of a function group. devices[i] is the function
// with requester ID g_groupRequesters[i]. Every member is bound to the driver
// with principal.
static void __SetGroup(const uuid_t* devices, uint64_t principal)
{
    unsigned int i;
    unsigned int j;

    __SetTranslatedRoutes();
    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        DmDmaDescription_t* route = &g_testRoutes[devices[i]];

        __SetFunction(devices[i], devices[0], principal);
        *route = g_testRoutes[4];
        route->HostId = devices[0];
        route->RequesterId = g_groupRequesters[i];
        route->RootBus = 0;
        route->PathLength = 1;
        memset(route->Path, 0, sizeof(route->Path));
        route->Path[0] = (uint8_t)g_groupRequesters[i];
        for (j = 0; j < TEST_GROUP_COUNT; j++) {
            if (j != i) {
                route->OtherMembers[route->OtherMemberCount++] = (DmDmaMember_t) {
                    .DeviceId = devices[j], .RequesterId = g_groupRequesters[j]
                };
            }
        }
    }
}

static void __RegisterGroup(void)
{
    for (unsigned int i = 0; i < TEST_GROUP_COUNT; i++) {
        assert(DmDmaRegisterDevice(g_groupDevices[i]) == OS_EOK);
    }
}

static void __RemoveGroup(void)
{
    for (unsigned int i = 0; i < TEST_GROUP_COUNT; i++) {
        __RemoveTestDevice(g_groupDevices[i]);
    }
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL && g_dmDmaState.Domains == NULL);
}

// The create request of the group: every member with its own requester ID, path
// and device ID, in requester order, and nothing in the unused entries.
static void __ExpectGroupRequest(void)
{
    static const OSDmaRequester_t noRequester = { 0 };
    const OSDmaDomainParameters_t* request = &g_domainCalls.LastCreate;
    unsigned int i;

    assert(request->RequesterCount == TEST_GROUP_COUNT && request->DeviceCount == TEST_GROUP_COUNT);
    assert(request->Host == TEST_GROUP_FIRST && request->AddressLimit == 0x2fff);
    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        const OSDmaRequester_t* requester = &request->Requesters[i];

        assert(requester->Kind == DMA_REQUESTER_PCI && requester->Segment == 2);
        assert(requester->Id == g_groupRequesters[i] && request->Devices[i] == g_groupDevices[i]);
        assert(requester->RootBus == 0 && requester->PathLength == 1);
        assert(requester->Path[0] == g_groupRequesters[i] && requester->Path[1] == 0);
    }
    for (; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        assert(!memcmp(&request->Requesters[i], &noRequester, sizeof(noRequester)) && request->Devices[i] == 0);
    }
    assert(request->WindowCount == 2);
    assert(!memcmp(request->Windows, g_testRoutes[4].RootWindows, 2 * sizeof(struct PciAddressWindow)));
}

// The members register in one order and leave in another. The first one creates
// the domain for all of them, with the same request in every order. The others
// only register into it. The last one to leave destroys it.
static void __ExpectGroupOrder(const unsigned int* registration, const unsigned int* removal)
{
    unsigned int   creates = g_domainCalls.Creates;
    unsigned int   registers = g_domainCalls.Registers;
    unsigned int   destroys = g_domainCalls.Destroys;
    DmDmaDomain_t* domain = NULL;
    uint64_t       id = 0;
    unsigned int   i;

    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        uuid_t device = g_groupDevices[registration[i]];

        assert(DmDmaRegisterDevice(device) == OS_EOK);
        assert(g_domainCalls.Creates == creates + 1 && g_domainCalls.Registers == registers + i + 1);
        if (i == 0) {
            __ExpectGroupRequest();
            domain = __FindDmaDevice(device)->Domain;
            id = domain->Id.Value;
            assert(domain->State == DmDmaDomainCreated && domain->LowestDevice == TEST_GROUP_FIRST);
            assert(g_dmDmaState.Domains == domain && domain->Next == NULL);
        }
        assert(__FindDmaDevice(device)->Domain == domain && domain->Members == i + 1);
        assert(g_domainCalls.LastRegister.Device == device && g_domainCalls.LastRegister.Domain.Value == id);
        assert(g_domainCalls.LastRegister.ResetGroup == TEST_GROUP_FIRST);
        assert(__FindDmaDevice(device)->Host->Device == TEST_GROUP_FIRST);
        assert(__FindDmaDevice(device)->Host->Devices == i + 1);
        assert(__KernelGroup(device) == __KernelGroup(g_groupDevices[registration[0]]));
    }

    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        assert(!__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
        assert(domain->Members == TEST_GROUP_COUNT - i && domain->State == DmDmaDomainCreated);
        __RemoveTestDevice(g_groupDevices[removal[i]]);
    }
    assert(__DomainRecordIsFreed(domain) && g_dmDmaState.Domains == NULL);
    assert(g_domainCalls.Destroys == destroys + 1 && g_domainCalls.LastDestroy.Value == id);
    assert(!g_domainCalls.AttachmentLiveAtDestroy);
    assert(g_dmDmaState.Hosts == NULL && g_dmDmaState.Devices == NULL);
}

static void __TestGroupOrders(void)
{
    __SetGroup(g_groupDevices, 0);
    for (unsigned int i = 0; i < SIZEOF_ARRAY(g_groupOrders); i++) {
        for (unsigned int j = 0; j < SIZEOF_ARRAY(g_groupOrders); j++) {
            __ExpectGroupOrder(&g_groupOrders[i][0], &g_groupOrders[j][0]);
        }
    }
}

// A group below a bridge. The members share every step of the path but the
// last one.
static void __TestGroupPath(void)
{
    static const uint32_t requesters[TEST_GROUP_COUNT] = { 0x0310, 0x0312, 0x0317 };
    unsigned int i;
    unsigned int j;
    unsigned int next;

    __SetGroup(g_groupDevices, 0);
    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        DmDmaDescription_t* route = &g_testRoutes[g_groupDevices[i]];

        route->RequesterId = requesters[i];
        route->RootBus = 1;
        route->PathLength = 2;
        route->Path[0] = 0x08;
        route->Path[1] = (uint8_t)requesters[i];
        for (j = 0, next = 0; j < TEST_GROUP_COUNT; j++) {
            if (j != i) {
                route->OtherMembers[next++].RequesterId = requesters[j];
            }
        }
    }
    __RegisterGroup();
    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        const OSDmaRequester_t* requester = &g_domainCalls.LastCreate.Requesters[i];

        assert(requester->Id == requesters[i] && requester->RootBus == 1 && requester->PathLength == 2);
        assert(requester->Path[0] == 0x08 && requester->Path[1] == (uint8_t)requesters[i]);
    }
    __RemoveGroup();
}

// The lowest device ID of the members names the domain record. The device of
// the lowest function need not have it.
static void __TestDomainNames(void)
{
    static const uuid_t devices[TEST_GROUP_COUNT] = { TEST_GROUP_THIRD, TEST_GROUP_FIRST, TEST_GROUP_SECOND };
    DmDmaDescription_t* route;
    DmDmaDomain_t*      domain;
    unsigned int        creates = g_domainCalls.Creates;
    unsigned int        i;

    __SetGroup(devices, 0);
    __RegisterGroup();
    domain = __FindDmaDevice(TEST_GROUP_THIRD)->Domain;
    assert(domain->LowestDevice == TEST_GROUP_FIRST && domain->Members == TEST_GROUP_COUNT);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->Domain == domain);
    assert(__FindDmaDevice(TEST_GROUP_SECOND)->Domain == domain);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->Host->Device == TEST_GROUP_THIRD);
    assert(g_domainCalls.Creates == creates + 1);
    __RemoveGroup();

    // Two devices of a platform bus report one host, and still have a domain
    // each, because neither route lists other members.
    for (i = 4; i < TEST_TRANSLATED_END; i++) {
        g_testRoutes[i] = (DmDmaDescription_t) {
            .HostId = 1, .RouteKind = DmDmaRouteKindTranslated, .RequesterKind = DmDmaRequesterDeviceTree,
            .RequesterId = 0x100 + i, .AddressLimit = UINT64_MAX, .CachePolicy = DmDmaCacheCoherent
        };
        assert(DmDmaRegisterDevice(i) == OS_EOK);
    }
    assert(g_domainCalls.Creates == creates + 3);
    assert(__FindDmaDevice(4)->Host == __FindDmaDevice(5)->Host);
    assert(__FindDmaDevice(4)->Domain != __FindDmaDevice(5)->Domain);
    assert(__FindDmaDevice(4)->Domain->LowestDevice == 4 && __FindDmaDevice(4)->Domain->Members == 1);
    assert(__FindDmaDevice(5)->Domain->LowestDevice == 5 && __FindDmaDevice(5)->Domain->Members == 1);
    // The record at the end of the list goes, and the other one stays.
    __RemoveTestDevice(4);
    assert(g_dmDmaState.Domains == __FindDmaDevice(5)->Domain && g_dmDmaState.Domains->Next == NULL);
    __RemoveTestDevice(5);
    assert(g_dmDmaState.Domains == NULL);

    // The longest list: all 8 functions of a device, with the lowest device ID
    // in the last entry.
    __SetGroup(g_groupDevices, 0);
    route = &g_testRoutes[TEST_GROUP_FIRST];
    route->OtherMemberCount = DM_DMA_MAX_OTHER_MEMBERS;
    for (i = 0; i < DM_DMA_MAX_OTHER_MEMBERS; i++) {
        route->OtherMembers[i] = (DmDmaMember_t) { .DeviceId = 30 - i, .RequesterId = 0x00F9 + i };
    }
    route->OtherMembers[DM_DMA_MAX_OTHER_MEMBERS - 1].DeviceId = 3;
    assert(DmDmaRegisterDevice(TEST_GROUP_FIRST) == OS_EOK);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->Domain->LowestDevice == 3);
    assert(g_domainCalls.LastCreate.RequesterCount == 8 && g_domainCalls.LastCreate.DeviceCount == 8);
    assert(g_domainCalls.LastCreate.Devices[0] == TEST_GROUP_FIRST && g_domainCalls.LastCreate.Devices[7] == 3);
    assert(g_domainCalls.LastCreate.Requesters[7].Id == 0x00FF);
    __RemoveTestDevice(TEST_GROUP_FIRST);
}

// One member of a registered group is removed and registered again, while the
// other two stay. The record keeps its name and its domain all the time, so the
// member finds it again and only registers into it.
static void __ExpectMemberReturns(uuid_t device)
{
    unsigned int   creates = g_domainCalls.Creates;
    unsigned int   registers = g_domainCalls.Registers;
    unsigned int   destroys = g_domainCalls.Destroys;
    DmDmaDomain_t* domain;
    uint64_t       id;

    __RegisterGroup();
    domain = __FindDmaDevice(device)->Domain;
    id = domain->Id.Value;
    assert(domain->Members == TEST_GROUP_COUNT && domain->LowestDevice == TEST_GROUP_FIRST);
    assert(g_domainCalls.Creates == creates + 1 && g_domainCalls.Registers == registers + TEST_GROUP_COUNT);

    __RemoveTestDevice(device);
    assert(!__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    assert(g_dmDmaState.Domains == domain && domain->Next == NULL);
    assert(domain->State == DmDmaDomainCreated && domain->Id.Value == id);
    assert(domain->Members == TEST_GROUP_COUNT - 1 && domain->LowestDevice == TEST_GROUP_FIRST);

    assert(DmDmaRegisterDevice(device) == OS_EOK);
    assert(__FindDmaDevice(device)->Domain == domain && __FindDmaDevice(device)->Id.Value != 0);
    assert(g_dmDmaState.Domains == domain && domain->Next == NULL);
    assert(domain->Members == TEST_GROUP_COUNT && domain->Id.Value == id);
    assert(g_domainCalls.Creates == creates + 1 && g_domainCalls.Registers == registers + TEST_GROUP_COUNT + 1);
    assert(g_domainCalls.LastRegister.Device == device && g_domainCalls.LastRegister.Domain.Value == id);
    assert(g_domainCalls.Destroys == destroys);

    for (unsigned int i = 0; i < TEST_GROUP_COUNT; i++) {
        assert(!__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
        __RemoveTestDevice(g_groupDevices[i]);
    }
    assert(__DomainRecordIsFreed(domain) && g_dmDmaState.Domains == NULL && g_dmDmaState.Hosts == NULL);
    assert(g_domainCalls.Destroys == destroys + 1 && g_domainCalls.LastDestroy.Value == id);
}

// The lowest device names the record. The record is still found by that name
// after the lowest device itself was away.
static void __TestGroupMemberReturns(void)
{
    __SetGroup(g_groupDevices, 0);
    __ExpectMemberReturns(TEST_GROUP_SECOND);
    __ExpectMemberReturns(TEST_GROUP_FIRST);
}

// A member whose own registration failed tries again in the same domain.
static void __TestGroupRetries(void)
{
    unsigned int   creates = g_domainCalls.Creates;
    unsigned int   registers = g_domainCalls.Registers;
    DmDmaDomain_t* domain;
    uint64_t       id;

    __SetGroup(g_groupDevices, 0);
    assert(DmDmaRegisterDevice(TEST_GROUP_FIRST) == OS_EOK);
    domain = __FindDmaDevice(TEST_GROUP_FIRST)->Domain;
    id = domain->Id.Value;
    g_domainCalls.RegisterStatus = OS_EOOM;
    assert(DmDmaRegisterDevice(TEST_GROUP_SECOND) == OS_EOOM);
    g_domainCalls.RegisterStatus = OS_EOK;
    assert(__FindDmaDevice(TEST_GROUP_SECOND)->Id.Value == 0 && domain->Members == 2);
    assert(DmDmaRegisterDevice(TEST_GROUP_SECOND) == OS_EOK && DmDmaRegisterDevice(TEST_GROUP_THIRD) == OS_EOK);
    assert(__FindDmaDevice(TEST_GROUP_SECOND)->Id.Value != 0 && domain->Members == 3 && domain->Id.Value == id);
    assert(g_domainCalls.Creates == creates + 1 && g_domainCalls.Registers == registers + 4);
    __RemoveGroup();

    // An error that is no refusal leaves the domain to the next member. The
    // first member then registers into the domain that the second one created.
    g_domainCalls.CreateStatus = OS_EOOM;
    assert(DmDmaRegisterDevice(TEST_GROUP_FIRST) == OS_EOOM);
    g_domainCalls.CreateStatus = OS_EOK;
    domain = __FindDmaDevice(TEST_GROUP_FIRST)->Domain;
    assert(domain->State == DmDmaDomainNotCreated && g_domainCalls.Creates == creates + 2);
    assert(DmDmaRegisterDevice(TEST_GROUP_SECOND) == OS_EOK);
    assert(__FindDmaDevice(TEST_GROUP_SECOND)->Domain == domain && domain->State == DmDmaDomainCreated);
    assert(g_domainCalls.Creates == creates + 3);
    __ExpectGroupRequest();
    assert(DmDmaRegisterDevice(TEST_GROUP_FIRST) == OS_EOK && DmDmaRegisterDevice(TEST_GROUP_THIRD) == OS_EOK);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->Id.Value != 0 && domain->Members == 3);
    assert(g_domainCalls.Creates == creates + 3);
    __RemoveGroup();

    // The second member is refused after the error of the first one. The retry
    // of the first one finds the refusal.
    g_domainCalls.CreateStatus = OS_EOOM;
    assert(DmDmaRegisterDevice(TEST_GROUP_FIRST) == OS_EOOM);
    g_domainCalls.CreateStatus = OS_ENOTSUPPORTED;
    assert(DmDmaRegisterDevice(TEST_GROUP_SECOND) == OS_EOK);
    g_domainCalls.CreateStatus = OS_EOK;
    g_warnings = 0;
    assert(DmDmaRegisterDevice(TEST_GROUP_FIRST) == OS_EOK && DmDmaRegisterDevice(TEST_GROUP_THIRD) == OS_EOK);
    assert(g_warnings == 0 && g_domainCalls.Creates == creates + 5);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->RouteState == DmDmaRouteUnavailable);
    __RemoveGroup();
}

// The kernel refuses the domain of a group. Every member ends up without DMA,
// the kernel is asked once, and one warning names the first member, the number
// of others and the reason.
static void __TestGroupRefusals(void)
{
    static const oserr_t refusals[] = { OS_ENOTSUPPORTED, OS_ENOENT, OS_ETIMEOUT, OS_EBUSY };
    unsigned int i;
    unsigned int j;

    __SetGroup(g_groupDevices, 0);
    for (i = 0; i < SIZEOF_ARRAY(refusals); i++) {
        const unsigned int* order = &g_groupOrders[i][0];
        unsigned int        creates = g_domainCalls.Creates;
        unsigned int        registers = g_domainCalls.Registers;
        unsigned int        destroys = g_domainCalls.Destroys;
        DmDmaDomain_t*      domain;
        char                text[64];

        g_warnings = 0;
        g_errors = 0;
        g_domainCalls.CreateStatus = refusals[i];
        for (j = 0; j < TEST_GROUP_COUNT; j++) {
            assert(DmDmaRegisterDevice(g_groupDevices[order[j]]) == OS_EOK);
        }
        g_domainCalls.CreateStatus = OS_EOK;

        assert(g_domainCalls.Creates == creates + 1 && g_domainCalls.Registers == registers);
        assert(g_warnings == 1 && g_errors == 0);
        snprintf(text, sizeof(text), "device %u and the 2 other members", g_groupDevices[order[0]]);
        assert(strstr(g_lastWarning, text) != NULL);
        snprintf(text, sizeof(text), "requester 0x%04x: %u", g_groupRequesters[order[0]], refusals[i]);
        assert(strstr(g_lastWarning, text) != NULL);

        domain = __FindDmaDevice(TEST_GROUP_FIRST)->Domain;
        assert(domain->State == DmDmaDomainRefused && domain->Members == TEST_GROUP_COUNT);
        for (j = 0; j < TEST_GROUP_COUNT; j++) {
            DmDmaAttachment_t* entry = __FindDmaDevice(g_groupDevices[j]);

            assert(entry->RouteState == DmDmaRouteUnavailable && entry->Host == NULL && entry->Id.Value == 0);
            assert(entry->Domain == domain);
        }
        assert(g_dmDmaState.Hosts == NULL);

        __RemoveGroup();
        assert(__DomainRecordIsFreed(domain) && g_domainCalls.Destroys == destroys);
    }
}

// The route of the second member has a wrong list of other members. It is
// refused before the kernel is asked. Restores the valid routes.
static void __ExpectMembersRefused(void)
{
    unsigned int creates = g_domainCalls.Creates;

    g_errors = 0;
    assert(DmDmaRegisterDevice(TEST_GROUP_SECOND) == OS_EINVALPARAMS);
    assert(g_errors == 1 && strstr(g_lastError, "device 12 has an invalid route") != NULL);
    assert(g_domainCalls.Creates == creates && __FindDmaDevice(TEST_GROUP_SECOND)->Id.Value == 0);
    __RemoveTestDevice(TEST_GROUP_SECOND);
    assert(g_dmDmaState.Domains == NULL);
    __SetGroup(g_groupDevices, 0);
}

static void __TestGroupValidation(void)
{
    DmDmaDescription_t* route = &g_testRoutes[TEST_GROUP_SECOND];
    DmDmaMember_t*      members = &route->OtherMembers[0];
    unsigned int        i;

    __SetGroup(g_groupDevices, 0);

    // One entry more than the list can hold. The entries that fit are valid.
    route->OtherMemberCount = DM_DMA_MAX_OTHER_MEMBERS + 1;
    route->RequesterId = 0x00F8;
    route->Path[0] = 0xF8;
    for (i = 0; i < DM_DMA_MAX_OTHER_MEMBERS; i++) {
        members[i] = (DmDmaMember_t) { .DeviceId = 30 + i, .RequesterId = 0x00F9 + i };
    }
    __ExpectMembersRefused();

    // A function of another device on the bus, and one on another bus.
    members[0].RequesterId = 0x00F0;
    __ExpectMembersRefused();
    members[1].RequesterId = 0x01FB;
    __ExpectMembersRefused();
    // The function itself, a repeated function and a wrong order.
    members[1].RequesterId = 0x00FA;
    __ExpectMembersRefused();
    members[0].RequesterId = 0x00FB;
    __ExpectMembersRefused();
    members[0].RequesterId = 0x00FB;
    members[1].RequesterId = 0x00F8;
    __ExpectMembersRefused();
    // The device IDs.
    members[1].DeviceId = UUID_INVALID;
    __ExpectMembersRefused();
    members[1].DeviceId = TEST_GROUP_SECOND;
    __ExpectMembersRefused();
    members[1].DeviceId = TEST_GROUP_FIRST;
    __ExpectMembersRefused();

    // Only a translated PCI route can have other members.
    *route = (DmDmaDescription_t) {
        .HostId = 1, .AddressLimit = 0x2fff, .CachePolicy = DmDmaCacheCoherent,
        .Map = { .Count = 1, .Ranges = {{ .PhysicalBase = 0x1000, .DeviceBase = 0x2000, .Length = 0x1000 }} },
        .OtherMemberCount = 1, .OtherMembers = {{ .DeviceId = TEST_GROUP_FIRST, .RequesterId = 1 }}
    };
    __ExpectMembersRefused();
    *route = (DmDmaDescription_t) {
        .HostId = 1, .RouteKind = DmDmaRouteKindTranslated, .RequesterKind = DmDmaRequesterDeviceTree,
        .RequesterId = 0x100, .AddressLimit = UINT64_MAX, .CachePolicy = DmDmaCacheCoherent,
        .OtherMemberCount = 1, .OtherMembers = {{ .DeviceId = TEST_GROUP_FIRST, .RequesterId = 0x101 }}
    };
    __ExpectMembersRefused();
}

// The other members are part of the route, as the domain was built from them.
// A member that finds another list at its bind is blocked.
static void __TestGroupChanges(MSContextSecurity_t* driver)
{
    OSDmaBindingResult_t result = { 0 };
    DmDmaDescription_t   left;
    DmDmaDescription_t   right;
    uint32_t             flags = 0;

    __SetGroup(g_groupDevices, driver->GlobalHandleID);
    left = g_testRoutes[TEST_GROUP_SECOND];
    right = left;
    assert(__SameDmaDescription(&left, &right));
    right.OtherMemberCount--;
    assert(!__SameDmaDescription(&left, &right) && !__SameDmaDescription(&right, &left));
    right = left;
    right.OtherMembers[1].DeviceId++;
    assert(!__SameDmaDescription(&left, &right));
    right = left;
    right.OtherMembers[1].RequesterId++;
    assert(!__SameDmaDescription(&left, &right));
    // Entries that are not in use do not count.
    right = left;
    right.OtherMembers[2].DeviceId = 40;
    assert(__SameDmaDescription(&left, &right));

    __RegisterGroup();
    g_testRoutes[TEST_GROUP_SECOND].OtherMemberCount = 1;
    assert(DmDmaBind(driver->GlobalHandleID, TEST_GROUP_SECOND, 1, &result, &flags) == OS_ECANCELLED);
    assert(__FindDmaDevice(TEST_GROUP_SECOND)->RouteState == DmDmaRouteChanged);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->RouteState == DmDmaRouteReady);
    __RemoveGroup();
}

// The kernel lets one process bind in a domain. When it refuses the driver of
// another member, deviced names the driver that holds the group. Without other
// members, or after another error, there is no such line.
static void __TestGroupHolder(MSContextSecurity_t* service, MSContextSecurity_t* driver, MSContextSecurity_t* other)
{
    OSDmaBindingResult_t held = { 0 };
    OSDmaBindingResult_t result = { 0 };
    uint64_t             otherPrincipal = other->GlobalHandleID;
    uint32_t             flags = 0;
    unsigned int         releases;
    char                 text[128];

    __SetGroup(g_groupDevices, driver->GlobalHandleID);
    g_testDevices[TEST_GROUP_SECOND].DriverPrincipal = otherPrincipal;
    __RegisterGroup();
    assert(DmDmaBind(driver->GlobalHandleID, TEST_GROUP_FIRST, 1, &held, &flags) == OS_EOK);
    releases = __LeasesReleased();

    g_bindStatus = OS_EPERMISSIONS;
    g_warnings = 0;
    assert(DmDmaBind(otherPrincipal, TEST_GROUP_SECOND, 1, &result, &flags) == OS_EPERMISSIONS);
    snprintf(text, sizeof(text), "device 12 is refused, driver %llu holds device 11 of the same function group",
             (unsigned long long)driver->GlobalHandleID);
    assert(g_warnings == 2 && strstr(g_lastWarning, text) != NULL);
    assert(__FindDmaDevice(TEST_GROUP_SECOND)->Binding.Lease == NULL && __LeasesReleased() == releases + 1);

    // Another error says nothing about the driver of another member.
    g_bindStatus = OS_EBUSY;
    g_warnings = 0;
    assert(DmDmaBind(otherPrincipal, TEST_GROUP_SECOND, 1, &result, &flags) == OS_EBUSY);
    assert(g_warnings == 1 && strstr(g_lastWarning, "kernel binding failed") != NULL);

    // Nor does a refusal of a device with a direct route.
    __SetFunction(TEST_FIRST_FUNCTION, TEST_FIRST_FUNCTION, driver->GlobalHandleID);
    __SetFunction(TEST_SECOND_FUNCTION, TEST_SECOND_FUNCTION, otherPrincipal);
    assert(DmDmaRegisterDevice(TEST_SECOND_FUNCTION) == OS_EOK && DmDmaRegisterDevice(TEST_FIRST_FUNCTION) == OS_EOK);
    g_bindStatus = OS_EOK;
    assert(DmDmaBind(driver->GlobalHandleID, TEST_FIRST_FUNCTION, 1, &result, &flags) == OS_EOK);
    g_bindStatus = OS_EPERMISSIONS;
    g_warnings = 0;
    assert(DmDmaBind(otherPrincipal, TEST_SECOND_FUNCTION, 1, &result, &flags) == OS_EPERMISSIONS);
    assert(g_warnings == 1);

    // A binding outside the group is never named as the one that holds it.
    assert(DmDmaBind(otherPrincipal, TEST_GROUP_SECOND, 1, &result, &flags) == OS_EPERMISSIONS);
    assert(strstr(g_lastWarning, text) != NULL);
    g_bindStatus = OS_EOK;

    g_current = driver;
    assert(DestroyHandle(held.Handle) == OS_EOK);
    assert(DestroyHandle(__FindDmaDevice(TEST_FIRST_FUNCTION)->Binding.Result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    __RemoveTestDevice(TEST_FIRST_FUNCTION);
    __RemoveTestDevice(TEST_SECOND_FUNCTION);

    // The holder has closed its binding, so the group is free for the next
    // driver.
    assert(DmDmaBind(otherPrincipal, TEST_GROUP_SECOND, 2, &result, &flags) == OS_EOK);
    assert(flags == DMA_CONTEXT_TRANSLATED);
    g_current = other;
    assert(DestroyHandle(result.Handle) == OS_EOK);
    g_current = service;
    __Drain();
    __RemoveGroup();
}

// One driver has two members of a group bound with DMA open, and its process
// ends. The group is one recovery group: one stop of the host device turns bus
// mastering off on all three functions, and both leases go after that. The
// whole group then stays stopped for the next driver.
static void __TestGroupDriverEnds(MSContextSecurity_t* service, MSContextSecurity_t* driver, MSContextSecurity_t* next)
{
    OSDmaBindingResult_t second;
    OSDmaBindingResult_t third;
    OSDmaBindingResult_t result = { 0 };
    uint64_t             principal = driver->GlobalHandleID;
    uint32_t             flags = 0;
    unsigned int         releases;
    unsigned int         i;

    __SetGroup(g_groupDevices, principal);
    __RegisterGroup();
    second = __BindRouteWithContext(service, driver, TEST_GROUP_SECOND, 1, DMA_CONTEXT_TRANSLATED);
    third = __BindRouteWithContext(service, driver, TEST_GROUP_THIRD, 1, DMA_CONTEXT_TRANSLATED);
    releases = __LeasesReleased();

    g_testDevices[TEST_GROUP_SECOND].State = DmDeviceDriverEnded;
    g_testDevices[TEST_GROUP_THIRD].State = DmDeviceDriverEnded;
    __EndDriver(service, driver, TEST_GROUP_SECOND, &second);
    __EndDriver(service, driver, TEST_GROUP_THIRD, &third);
    assert(DmDmaForgetDriver(TEST_GROUP_SECOND, principal) == OS_EBUSY);
    assert(DmDmaForgetDriver(TEST_GROUP_THIRD, principal) == OS_EBUSY);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->Host->State == DmDmaHostStopPending);
    assert(__LeasesReleased() == releases);

    usched_mtx_lock(&g_dmDmaLock);
    __ProcessDmaStops(&g_testTime);
    usched_mtx_unlock(&g_dmDmaLock);
    assert(__FindDmaDevice(TEST_GROUP_FIRST)->Host->State == DmDmaHostStopped);
    assert(g_functionStops[TEST_GROUP_FIRST] == 1);
    assert(g_functionStops[TEST_GROUP_SECOND] == 0 && g_functionStops[TEST_GROUP_THIRD] == 0);
    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        assert(g_commandRegisters[g_groupDevices[i]] == TEST_COMMAND_MEMORY);
    }
    assert(__LeasesReleased() == releases + 2);
    assert(DmDmaForgetDriver(TEST_GROUP_SECOND, principal) == OS_EOK);
    assert(DmDmaForgetDriver(TEST_GROUP_THIRD, principal) == OS_EOK);

    for (i = 0; i < TEST_GROUP_COUNT; i++) {
        g_testDevices[g_groupDevices[i]].State = DmDeviceNoDriver;
        g_testDevices[g_groupDevices[i]].DriverPrincipal = next->GlobalHandleID;
        assert(DmDmaBind(next->GlobalHandleID, g_groupDevices[i], 1, &result, &flags) == OS_ECANCELLED);
    }
    __RemoveGroup();
    assert(g_contextReferences == 0);
}

static void __TestRepeatedEvent(void)
{
    DMAAttachment_t* native;
    DmDmaAttachment_t* entry;
    DmDmaHost_t* host;
    unsigned int stops = g_stopCalls;

    g_testDevices[2].State = DmDeviceNoDriver;
    assert(DmDmaRegisterDevice(2) == OS_EOK);
    entry = __FindDmaDevice(2);
    native = __FindTestAttachment(g_manager, entry->Id.Value);
    MutexLock(&g_manager->Lock);
    DMAAttachmentQueueEventLocked(g_manager, native, 0, 1, DMA_ATTACHMENT_STOP_REQUIRED);
    native->Event.Sequence = UINT64_MAX;
    MutexUnlock(&g_manager->Lock);
    g_stopStatus = OS_ENOTSUPPORTED;
    __DmaRecoveryJob(NULL, NULL);
    assert(g_sleepCalls == 2 && g_stopCalls == stops + 1);
    assert(native->Event.Sequence == UINT64_MAX && g_manager->PendingEvents.count != 0);
    assert(g_dmDmaState.ManagerState == DmDmaManagerUnavailable && g_dmDmaState.Manager == UUID_INVALID);
    // The fixture has no bindings. Model process exit for the service records,
    // which production keeps after failure because real bus guards may remain.
    entry = g_dmDmaState.Devices;
    host = g_dmDmaState.Hosts;
    assert(entry->Next == NULL && host->Next == NULL && entry->Binding.Lease == NULL);
    free(entry);
    free(host);
    g_dmDmaState.Devices = NULL;
    g_dmDmaState.Hosts = NULL;
    // Kernel exhaustion intentionally pins the closed manager until reboot.
    // Reuse the native suite's reboot cleanup after verifying that state.
    assert(g_manager != NULL && g_manager->State == DMAManagerClosed);
    list_remove(&g_manager->PendingEvents, &native->Event.Link);
    list_remove(&g_manager->Registry.Attachments, &native->Link);
    g_manager->Registry.Count = 0;
    while (g_manager->Registry.Groups.head != NULL) {
        DMARecoveryGroup_t* group = g_manager->Registry.Groups.head->value;
        list_remove(&g_manager->Registry.Groups, &group->Link);
        DMARecoveryGroupRelease(&group);
    }
    kfree(native);
    DMAManagerDetachClosed(g_manager);
}

int main(void)
{
    MSContextSecurity_t service;
    MSContextSecurity_t driver;
    MSContextSecurity_t nextDriver;
    MSContextSecurity_t otherDriver;
    assert(InitializeHandles() == OS_EOK);
    assert(HandleSetsInitialize() == OS_EOK);
    __NewGroup(&service);
    __NewGroup(&driver);
    __NewGroup(&nextDriver);
    __NewGroup(&otherDriver);
    g_current = &service;
    usched_mtx_init(&g_dmDmaLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_dmDevicesLock, USCHED_MUTEX_PLAIN);
    __TestStartupFailures();
    __TestRegistration();
    __TestNoDmaRoute();
    __TestDomainRecordBeforeCreate();
    __TestTranslatedRegistration();
    __TestTranslatedRefusals();
    __TestDomainRemovalWithoutManager();
    __TestLastMemberDestroysDomain();
    __TestRecordAllocationFailures();
    __TestTableLimit();
    __TestUnknownHostStart();
    __TestTranslatedPaths();
    __TestTranslatedDescriptionChanges();
    __TestDeviceTreeTranslatedRegistration();
    __TestAcpiTranslatedRegistration();
    __TestGatherDomainWindows();
    __TestBinding(&service, &driver);
    __TestForgetDriver(&service, &driver, &nextDriver);
    __TestLateLeaseRelease(&service, &driver, &nextDriver);
    __TestTranslatedBinding(&service, &driver);
    __TestRecovery(&service, &driver);
    __TestStopRetryDelays();
    __TestBusyStopSleeps();
    __TestFunctionGroups(&service, &driver, &nextDriver, &otherDriver);
    __TestRp1Group(&service, &driver, &nextDriver, &otherDriver);
    __TestBindWithoutRegisteredRoute(&driver);
    __TestDirectDeviceGroups(&service, &driver, &nextDriver, &otherDriver);
    __TestGroupOrders();
    __TestGroupPath();
    __TestDomainNames();
    __TestGroupMemberReturns();
    __TestGroupRetries();
    __TestGroupRefusals();
    __TestGroupValidation();
    __TestGroupChanges(&driver);
    __TestGroupHolder(&service, &driver, &otherDriver);
    __TestGroupDriverEnds(&service, &driver, &nextDriver);
    // Repeated readiness must sleep. A sleep failure closes the manager.
    __TestRepeatedEvent();
    assert(g_dmDmaState.ManagerState == DmDmaManagerUnavailable && g_dmDmaState.Manager == UUID_INVALID);
    assert(DmDmaInitialize() == OS_ECANCELLED);
    g_current = NULL;
    DestroyHandleGrantsTable(service.HandleTable);
    DestroyHandleGrantsTable(driver.HandleTable);
    DestroyHandleGrantsTable(nextDriver.HandleTable);
    DestroyHandleGrantsTable(otherDriver.HandleTable);
    ReleaseGlobalHandle(service.GlobalHandleID);
    ReleaseGlobalHandle(driver.GlobalHandleID);
    ReleaseGlobalHandle(nextDriver.GlobalHandleID);
    ReleaseGlobalHandle(otherDriver.GlobalHandleID);
    __Drain();
    assert(g_handles.element_count == 0 && g_allocations == 0);
    puts("DMA service: registration, translated domains, root windows, grouping, retry history, idle generations, "
         "confirmed-stop ordering, one recovery group per PCI function and one domain per function group passed");
    return 0;
}
