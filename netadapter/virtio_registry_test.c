/** Test the module side of the Virtio network driver: main.c and interrupt.c.
 * Covers the device list, failed setups and teardowns, the unload, and which
 * device an interrupt event reaches. Device setup, the queues and the common
 * Ethernet code are stand-ins here. virtio_test.c covers the real ones.
 */
#include "virtio-net.h"
#include <ddk/interrupts/pci.h>
#include <event.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "virtio_registry_test:%d: %s\n", __LINE__, #x);                        \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

// from_sys_device is replaced below, so the test needs no whole description.
#define __DDK_CONVERT_H__
struct sys_device;
static void* from_sys_device(const struct sys_device* description);

// The runner names the directory of the driver, so a mutation can use a copy.
#include "main.c"

#define DEVICES 8

/** What the test asks of the setup and teardown of one device, and what came. */
struct TestDevice {
    VirtioNetDevice_t* Device;
    // Result of the setup. The interrupt is set up unless FailBeforeInterrupt.
    oserr_t            SetupStatus;
    bool               FailBeforeInterrupt;
    oserr_t            TeardownStatus;
    bool               Published;
    unsigned           Setups;
    unsigned           Teardowns;
    unsigned           Disables;
    unsigned           Polls;
    unsigned           LinkReads;
    unsigned           Faults;
    unsigned           Protocols;
};
static struct TestDevice g_test[DEVICES];

static bool     g_locked;
static bool     g_convertFails;
static size_t   g_deviceLength = sizeof(BusDevice_t);
static uint64_t g_deviceStatus;
static oserr_t  g_statusReadResult;

// Descriptors are handed out in order. Raised is the counter of the event.
#define DESCRIPTORS 64
static struct TestDescriptor {
    bool Open;
    bool Watched;
    int  Raised;
} g_descriptors[DESCRIPTORS];
static int g_nextDescriptor = 10;

// The step of the interrupt setup that fails, counted from one.
static unsigned g_interruptStep;
static unsigned g_failInterruptStep;
static oserr_t  g_interruptReleaseStatus;

gracht_protocol_t ctt_driver_server_protocol;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

static struct TestDevice*
__Test(
    _In_ const VirtioNetDevice_t* device)
{
    uuid_t id = device->BusDevice->Base.Id;

    CHECK(g_locked && id < DEVICES && g_test[id].Device == device);
    return &g_test[id];
}

/**
 * Stand-ins for the common Ethernet code.
 */

void
EthernetLock(void)
{
    CHECK(!g_locked);
    g_locked = true;
}

void
EthernetUnlock(void)
{
    CHECK(g_locked);
    g_locked = false;
}

gracht_server_t*
EthernetServer(void)
{
    return NULL;
}

oserr_t
EthernetServiceInitialize(void)
{
    return OS_EOK;
}

EthernetDevice_t*
EthernetFindDevice(
    _In_ uuid_t deviceId)
{
    CHECK(g_locked && deviceId < DEVICES);
    return g_test[deviceId].Published ? &g_test[deviceId].Device->Adapter : NULL;
}

// The real functions use state that only a published adapter has.
void
EthernetPoll(
    _In_ EthernetDevice_t* device)
{
    struct TestDevice* test = __Test(device->Controller);

    CHECK(test->Published);
    test->Polls++;
}

oserr_t
EthernetReadConfiguration(
    _InOut_ EthernetDevice_t* device)
{
    struct TestDevice* test = __Test(device->Controller);

    CHECK(test->Published);
    test->LinkReads++;
    return OS_EOK;
}

void
EthernetFault(
    _InOut_ EthernetDevice_t* device,
    _In_    oserr_t           status)
{
    struct TestDevice* test = __Test(device->Controller);

    CHECK(test->Published && status == (g_statusReadResult != OS_EOK ? g_statusReadResult : OS_EDEVFAULT));
    test->Faults++;
}

/**
 * Stand-ins for device.c and the Virtio transport.
 */

oserr_t
VirtioNetDeviceCreate(
    _InOut_ VirtioNetDevice_t* device,
    _In_    BusDevice_t*       busDevice)
{
    struct TestDevice* test;
    oserr_t            status;

    CHECK(busDevice->Base.Id < DEVICES);
    test = &g_test[busDevice->Base.Id];
    CHECK(test->Device == NULL);
    test->Device = device;
    test->Setups++;
    device->BusDevice = busDevice;
    device->EventDescriptor = -1;
    device->Adapter.Controller = device;
    if (test->FailBeforeInterrupt) {
        return test->SetupStatus;
    }

    status = VirtioNetRegisterInterrupt(device);
    if (status != OS_EOK) {
        return status;
    }
    test->Published = test->SetupStatus == OS_EOK;
    return test->SetupStatus;
}

oserr_t
VirtioNetDeviceDestroy(
    _InOut_ VirtioNetDevice_t* device)
{
    struct TestDevice* test = __Test(device);

    test->Teardowns++;
    test->Published = false;
    if (test->TeardownStatus != OS_EOK) {
        return test->TeardownStatus;
    }
    CHECK(VirtioNetUnregisterInterrupt(device) == OS_EOK);
    // main.c frees the device now. The sanitizer reports one that it does not.
    test->Device = NULL;
    return OS_EOK;
}

oserr_t
VirtioPciTransportDisable(
    _In_ VirtioPciTransport_t* transport)
{
    __Test((VirtioNetDevice_t*)((char*)transport - offsetof(VirtioNetDevice_t, Transport)))->Disables++;
    return OS_EOK;
}

oserr_t
VirtioPciRegionRead(
    _In_  const VirtioPciRegion_t* region,
    _In_  uint32_t                 offset,
    _In_  size_t                   width,
    _Out_ uint64_t*                value)
{
    (void)region;
    CHECK(offset == offsetof(VirtioPciCommonConfiguration_t, DeviceStatus) && width == 1);
    *value = g_deviceStatus;
    return g_statusReadResult;
}

/**
 * Stand-ins for the interrupt and the event descriptor.
 */

int
eventd(
    unsigned int initialValue,
    unsigned int flags)
{
    CHECK(initialValue == 0 && flags == EVT_RESET_EVENT && g_nextDescriptor < DESCRIPTORS);
    g_descriptors[g_nextDescriptor] = (struct TestDescriptor){.Open = true};
    return g_nextDescriptor++;
}

int
ioset_ctrl(
    int                 set,
    int                 operation,
    int                 descriptor,
    struct ioset_event* event)
{
    // The event must name the descriptor. A pointer to the device could be used
    // after the device is gone.
    CHECK(descriptor >= 0 && g_descriptors[descriptor].Open);
    CHECK(event->events == IOSETSYN && event->data.iod == descriptor);
    CHECK(g_descriptors[descriptor].Watched == (operation == IOSET_DEL));
    g_descriptors[descriptor].Watched = operation == IOSET_ADD;
    return 0;
}

int
__wrap_ioctl(
    int           descriptor,
    unsigned long request,
    ...)
{
    va_list arguments;
    int*    value;

    CHECK(descriptor >= 0 && g_descriptors[descriptor].Open);
    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    if ((unsigned int)request == (unsigned int)FIONREAD) {
        *value = g_descriptors[descriptor].Raised;
    }
    return 0;
}

int
__wrap_read(
    int          descriptor,
    void*        buffer,
    unsigned int length)
{
    CHECK(g_descriptors[descriptor].Open && g_descriptors[descriptor].Raised == 1 && length == 4);
    g_descriptors[descriptor].Raised = 0;
    memset(buffer, 0, length);
    return (int)length;
}

int
__wrap_close(
    int descriptor)
{
    CHECK(g_descriptors[descriptor].Open && !g_descriptors[descriptor].Watched);
    g_descriptors[descriptor].Open = false;
    return 0;
}

int
gracht_server_get_aio_handle(
    gracht_server_t* server)
{
    (void)server;
    return 3;
}

static oserr_t
__InterruptStep(void)
{
    return ++g_interruptStep == g_failInterruptStep ? OS_EUNKNOWN : OS_EOK;
}

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    (void)interrupt;
    (void)device;
    g_interruptStep = 0;
}

oserr_t
DeviceInterruptAllocatePci(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           min,
    _In_    uint32_t           optimal,
    _In_    uint32_t           modes,
    _Out_   uint32_t*          countOut)
{
    (void)interrupt;
    CHECK(min == 1 && optimal == 1 && modes == INTERRUPT_STRATEGY_ANY);
    *countOut = 1;
    return __InterruptStep();
}

uint32_t
DeviceInterruptGetPciMode(
    _In_ const DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    return INTERRUPT_STRATEGY_MSIX;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    (void)interrupt;
    CHECK(index == 0 && g_descriptors[descriptor].Open && g_descriptors[descriptor].Watched);
    return __InterruptStep();
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    (void)interrupt;
    CHECK(index == 0 && handler == (InterruptHandler_t)OnFastInterrupt);
    return __InterruptStep();
}

oserr_t
DeviceInterruptAddIoResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    DeviceIo_t*        ioSpace)
{
    (void)interrupt;
    (void)index;
    (void)ioSpace;
    return __InterruptStep();
}

oserr_t
DeviceInterruptAddMemoryResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    uintptr_t          address,
    _In_    size_t             length,
    _In_    unsigned int       flags)
{
    (void)interrupt;
    (void)index;
    (void)address;
    (void)flags;
    CHECK(length == sizeof(VirtioNetInterruptResource_t));
    return __InterruptStep();
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    return __InterruptStep();
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    return g_interruptReleaseStatus;
}

/**
 * Stand-ins for the module server and the messages of deviced.
 */

int
gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    (void)server;
    CHECK(protocol == &ctt_driver_server_protocol);
    return 0;
}

int
ctt_driver_event_device_protocol_single(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t    client,
    _In_ uuid_t           deviceId,
    _In_ const char*      name,
    _In_ uint16_t         protocol)
{
    (void)server;
    CHECK(client == 7 && !strcmp(name, "netadapter") && protocol == SERVICE_CTT_NETADAPTER_ID);
    g_test[deviceId].Protocols++;
    return 0;
}

int
ctt_driver_ioctl_response(
    _In_ struct gracht_message* message,
    _In_ uint8_t*               data,
    _In_ uint32_t               count,
    _In_ oserr_t                status)
{
    (void)message;
    (void)data;
    (void)count;
    CHECK(status == OS_ENOTSUPPORTED);
    return 0;
}

static void*
from_sys_device(
    _In_ const struct sys_device* description)
{
    BusDevice_t* device;

    if (g_convertFails) {
        return NULL;
    }
    device = calloc(1, sizeof(BusDevice_t));
    CHECK(device != NULL);
    device->Base.Id = description->content.bus.id;
    device->Base.Length = g_deviceLength;
    device->Base.Identification.Description = strdup("card");
    return device;
}

static void
__Register(
    _In_ uuid_t deviceId)
{
    struct sys_device description = {.content_type = SYS_DEVICE_CONTENT_BUS};

    description.content.bus.id = deviceId;
    ctt_driver_register_device_invocation(NULL, &description);
    CHECK(!g_locked);
}

// Signal a descriptor as the fast handler does, and let the module loop see it.
static oserr_t
__Signal(
    _In_ int                descriptor,
    _In_ VirtioNetDevice_t* device,
    _In_ uint8_t            pending)
{
    struct ioset_event event = {.events = IOSETSYN, .data.iod = descriptor};
    oserr_t            status;

    if (device != NULL) {
        atomic_fetch_or(&device->InterruptResource.PendingStatus, pending);
        g_descriptors[descriptor].Raised = 1;
    }
    status = OnEvent(&event);
    CHECK(!g_locked);
    return status;
}

static unsigned
__Protocols(
    _In_ uuid_t deviceId)
{
    struct gracht_message message = {.client = 7};

    ctt_driver_get_device_protocols_invocation(&message, deviceId);
    CHECK(!g_locked);
    return g_test[deviceId].Protocols;
}

static void
__TestRegistration(void)
{
    struct sys_device description = {.content_type = SYS_DEVICE_CONTENT_BASE};

    // Only whole descriptions of PCI devices are taken.
    ctt_driver_register_device_invocation(NULL, &description);
    description.content_type = SYS_DEVICE_CONTENT_BUS;
    description.content.bus.ios_count = DEVICEMANAGER_MAX_IOSPACES + 1;
    ctt_driver_register_device_invocation(NULL, &description);
    g_convertFails = true;
    __Register(1);
    g_convertFails = false;
    g_deviceLength--;
    __Register(1);
    g_deviceLength++;
    CHECK(list_count(&g_devices) == 0);

    __Register(1);
    __Register(2);
    CHECK(g_test[1].Setups == 1 && g_test[2].Setups == 1 && list_count(&g_devices) == 2);
    CHECK(__Protocols(1) == 1 && __Protocols(3) == 0);

    // A second registration of the same device changes nothing.
    __Register(1);
    CHECK(g_test[1].Setups == 1 && g_test[1].Teardowns == 0 && list_count(&g_devices) == 2);
    CHECK(OnDeviceRemove(1, DeviceRemoveGone) == OS_ENOTSUPPORTED && g_test[1].Teardowns == 0);
}

static void
__TestEvents(void)
{
    VirtioNetDevice_t* device = g_test[1].Device;
    int                descriptor = device->EventDescriptor;

    // An event reaches its own device only.
    CHECK(__Signal(descriptor, device, VIRTIO_ISR_QUEUE_INTERRUPT) == OS_EOK);
    CHECK(g_test[1].Polls == 1 && g_test[1].LinkReads == 0 && g_test[2].Polls == 0);
    CHECK(g_descriptors[descriptor].Raised == 0);
    CHECK(__Signal(descriptor, device, VIRTIO_ISR_CONFIG_INTERRUPT) == OS_EOK);
    CHECK(g_test[1].Polls == 1 && g_test[1].LinkReads == 1 && g_test[1].Faults == 0);

    // The work of an event that was taken already is not done again.
    CHECK(__Signal(descriptor, device, 0) == OS_EOK);
    CHECK(g_test[1].Polls == 1 && g_test[1].LinkReads == 1);

    // A device that has failed, or does not answer, faults its session.
    g_deviceStatus = VIRTIO_STATUS_DEVICE_NEEDS_RESET;
    CHECK(__Signal(descriptor, device, VIRTIO_ISR_CONFIG_INTERRUPT) == OS_EOK && g_test[1].Faults == 1);
    g_deviceStatus = VIRTIO_STATUS_FAILED;
    CHECK(__Signal(descriptor, device, VIRTIO_ISR_CONFIG_INTERRUPT) == OS_EOK && g_test[1].Faults == 2);
    g_deviceStatus = 0;
    g_statusReadResult = OS_ETIMEOUT;
    CHECK(__Signal(descriptor, device, VIRTIO_ISR_CONFIG_INTERRUPT) == OS_EOK && g_test[1].Faults == 3);
    g_statusReadResult = OS_EOK;
    CHECK(g_test[1].LinkReads == 1);

    // Only signals are taken.
    CHECK(OnEvent(NULL) == OS_ENOENT && OnEvent(&(struct ioset_event){.data.iod = descriptor}) == OS_ENOENT);
}

/**
 * A device whose setup failed and could be released is gone. One that could not
 * be released stays on the list, but nothing is done with it any more.
 */
static void
__TestFailedDevices(void)
{
    unsigned polls = g_test[1].Polls + g_test[2].Polls;
    int      descriptor = g_nextDescriptor;

    // The last event of a device can arrive when the device is gone.
    g_test[3].SetupStatus = OS_EDEVFAULT;
    __Register(3);
    CHECK(g_test[3].Teardowns == 1 && g_test[3].Device == NULL && list_count(&g_devices) == 2);
    CHECK(!g_descriptors[descriptor].Open && __Protocols(3) == 0);
    CHECK(__Signal(descriptor, NULL, 0) == OS_ENOENT);
    CHECK(g_test[1].Polls + g_test[2].Polls == polls);

    // The events of the module server go on to it.
    CHECK(__Signal(5, NULL, 0) == OS_ENOENT);

    // The interrupt of a device that could not be stopped can still come.
    g_test[4].SetupStatus = OS_EDEVFAULT;
    g_test[4].TeardownStatus = OS_EDEVFAULT;
    __Register(4);
    CHECK(g_test[4].Teardowns == 1 && list_count(&g_devices) == 3 && __Protocols(4) == 0);
    CHECK(__Signal(g_test[4].Device->EventDescriptor, g_test[4].Device,
                   VIRTIO_ISR_QUEUE_INTERRUPT | VIRTIO_ISR_CONFIG_INTERRUPT) == OS_EOK);
    CHECK(g_test[4].Polls == 0 && g_test[4].LinkReads == 0);
    CHECK(g_descriptors[g_test[4].Device->EventDescriptor].Raised == 0);

    // It is still there, so its device cannot be registered again.
    __Register(4);
    CHECK(g_test[4].Setups == 1 && list_count(&g_devices) == 3);

    // One that has no interrupt has no event either.
    g_test[5].SetupStatus = OS_ENOTSUPPORTED;
    g_test[5].FailBeforeInterrupt = true;
    g_test[5].TeardownStatus = OS_EDEVFAULT;
    __Register(5);
    CHECK(list_count(&g_devices) == 4 && __Signal(-1, NULL, 0) == OS_ENOENT);
}

/**
 * Each step of the interrupt setup can fail. The descriptor is closed then,
 * unless the interrupt could not be released and may still use it.
 */
static void
__TestInterruptSetup(void)
{
    BusDevice_t       bus = {0};
    VirtioNetDevice_t device = {.BusDevice = &bus, .EventDescriptor = -1};
    int               descriptor;

    for (unsigned step = 1; step <= 6; ++step) {
        descriptor = g_nextDescriptor;
        g_failInterruptStep = step;
        CHECK(VirtioNetRegisterInterrupt(&device) == OS_EUNKNOWN && g_interruptStep == step);
        CHECK(!g_descriptors[descriptor].Open && device.EventDescriptor == -1);
    }

    descriptor = g_nextDescriptor;
    g_interruptReleaseStatus = OS_EBUSY;
    CHECK(VirtioNetRegisterInterrupt(&device) == OS_EUNKNOWN);
    CHECK(g_descriptors[descriptor].Open && g_descriptors[descriptor].Watched);
    CHECK(device.EventDescriptor == descriptor);
    g_interruptReleaseStatus = OS_EOK;
    CHECK(VirtioNetUnregisterInterrupt(&device) == OS_EOK && !g_descriptors[descriptor].Open);
    g_failInterruptStep = 0;

    CHECK(VirtioNetRegisterInterrupt(&device) == OS_EOK && g_interruptStep == 6);
    CHECK(device.InterruptResource.MsixEnabled && device.Transport.MsixEnabled);
    CHECK(VirtioNetUnregisterInterrupt(&device) == OS_EOK && device.EventDescriptor == -1);
}

static void
__TestUnload(void)
{
    unsigned teardowns[DEVICES];

    // Unload is final: each device gets one more teardown, and one that fails is
    // disabled on PCI instead of being kept for a retry that never comes.
    for (unsigned i = 0; i < DEVICES; ++i) {
        teardowns[i] = g_test[i].Teardowns;
    }
    g_test[2].TeardownStatus = OS_EDEVFAULT;
    g_test[5].TeardownStatus = OS_EOK;
    OnUnload();
    CHECK(!g_locked && list_count(&g_devices) == 0);
    for (unsigned i = 1; i <= 5; ++i) {
        CHECK(g_test[i].Teardowns == teardowns[i] + (i != 3));
        CHECK(g_test[i].Disables == (i == 2 || i == 4));
    }

    // The two that failed were not freed, as their interrupt may still come.
    CHECK(g_descriptors[g_test[2].Device->EventDescriptor].Open);
    CHECK(__Signal(g_test[2].Device->EventDescriptor, NULL, 0) == OS_ENOENT);

    OnUnload();
    CHECK(g_test[2].Teardowns == teardowns[2] + 1 && g_test[2].Disables == 1);
}

int
main(void)
{
    CHECK(OnLoad() == OS_EOK);
    __TestInterruptSetup();
    __TestRegistration();
    __TestEvents();
    __TestFailedDevices();
    __TestUnload();
    puts("virtio-net registry: events reach their own device, failed teardowns stay private and unload disables "
         "undestroyed devices");
    return 0;
}
