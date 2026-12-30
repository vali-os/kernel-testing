// The removal of a hub with devices behind it in usbd. The real registries, the
// enumeration and the port events of usbd (devices.c, hubs.c, controllers.c,
// port_event.c) run against a model of the bus: which device is on which port, and
// what the controller driver and deviced answer to a removal.
#include "../services/usbd/devices.c"
#include "../services/usbd/configuration.c"
#include "../services/usbd/hubs.c"
#include "../services/usbd/controllers.c"
#include "../services/usbd/port_event.c"
#include "../librt/libds/hashtable.c"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// From the address sanitizer: the bytes that are allocated now.
size_t __sanitizer_get_current_allocated_bytes(void);

#define TEST_CONTROLLER 10 // Device ID of the controller, and of its root hub.
#define TEST_HOST       73 // The driver of the controller.
#define TEST_HUBS       74 // The driver of the hubs.

static int g_errno;
int* __errno(void) { return &g_errno; }
void* dsalloc(size_t size) { return malloc(size); }
void dsfree(void* memory) { free(memory); }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// What the ports read as. Every port that is not on the list is empty.
static struct {
    uuid_t HubId;
    int    Port;
    bool   Enabled;
} g_plugs[16];

static uuid_t               g_nextId;
static uint8_t              g_deviceClass;
static uint16_t             g_product;
static enum USBSpeed        g_speed;
static enum USBTransferCode g_configurationResult;

// The removal steps, one letter and the device ID each: D is the detach and U the
// removal in deviced.
static char     g_steps[256];
static uuid_t   g_failDetach;
static uuid_t   g_failUnregister;
static uuid_t   g_removedIds[32];
static int      g_removedCount;

static int      g_errors;
static int      g_warnings;
static int      g_debugs;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)format;
    g_errors += level == OSSYSLOGLEVEL_ERROR ? 1 : 0;
    g_warnings += level == OSSYSLOGLEVEL_WARNING ? 1 : 0;
    g_debugs += level == OSSYSLOGLEVEL_DEBUG ? 1 : 0;
}

int timespec_get(struct timespec* time, int base) { memset(time, 0, sizeof(*time)); return base; }
void timespec_add(const struct timespec* a, const struct timespec* b, struct timespec* result) { *result = *a; }
int usched_job_sleep(const struct timespec* until) { (void)until; return 0; }
gracht_client_t* GetGrachtClient(void) { return NULL; }

// ---------------------------------------------------------------------------
// The registry of usbd, looked at from outside.
// ---------------------------------------------------------------------------
static UsbPortDevice_t*
__DeviceOn(
    _In_ uuid_t hubId,
    _In_ int    port)
{
    UsbHub_t* hub = UsbCoreHubsGet(hubId);

    CHECK(hub != NULL);
    return hub->Ports[port] != NULL ? hub->Ports[port]->Device : NULL;
}

static bool
__IsReserved(
    _In_ uint8_t address)
{
    UsbController_t* controller = UsbCoreControllerGet(TEST_CONTROLLER);

    CHECK(controller != NULL);
    return (controller->AddressMap[address / 32] & (1U << (address % 32))) != 0;
}

static int
__CountReserved(void)
{
    int count = 0;

    for (int i = 1; i < 128; i++) {
        count += __IsReserved((uint8_t)i) ? 1 : 0;
    }
    return count;
}

// ---------------------------------------------------------------------------
// The model of the bus and of deviced.
// ---------------------------------------------------------------------------
static void
__Plug(
    _In_ uuid_t hubId,
    _In_ int    port)
{
    for (int i = 0; i < 16; i++) {
        if (g_plugs[i].HubId == UUID_INVALID) {
            g_plugs[i].HubId = hubId;
            g_plugs[i].Port = port;
            g_plugs[i].Enabled = false;
            return;
        }
    }
    CHECK(!"no room for a plug");
}

static void
__Unplug(
    _In_ uuid_t hubId,
    _In_ int    port)
{
    for (int i = 0; i < 16; i++) {
        if (g_plugs[i].HubId == hubId && g_plugs[i].Port == port) {
            g_plugs[i].HubId = UUID_INVALID;
            return;
        }
    }
    CHECK(!"the port is empty");
}

// A port call names a hub that is registered, with its own driver.
static void
__ReadPort(
    _In_  uuid_t               driverId,
    _In_  uuid_t               hubId,
    _In_  uint8_t              port,
    _In_  bool                 reset,
    _Out_ USBPortDescriptor_t* descriptor)
{
    CHECK(UsbCoreHubsGet(hubId) != NULL && driverId == (hubId == TEST_CONTROLLER ? TEST_HOST : TEST_HUBS));
    *descriptor = (USBPortDescriptor_t) { .Speed = g_speed };
    for (int i = 0; i < 16; i++) {
        if (g_plugs[i].HubId == hubId && g_plugs[i].Port == port) {
            g_plugs[i].Enabled |= reset;
            descriptor->Connected = 1;
            descriptor->Enabled = g_plugs[i].Enabled ? 1 : 0;
        }
    }
}

oserr_t
UsbHubResetPort(uuid_t driverId, uuid_t hubId, uint8_t port, USBPortDescriptor_t* descriptor)
{
    __ReadPort(driverId, hubId, port, true, descriptor);
    return OS_EOK;
}

oserr_t
UsbHubQueryPort(uuid_t driverId, uuid_t hubId, uint8_t port, USBPortDescriptor_t* descriptor)
{
    __ReadPort(driverId, hubId, port, false, descriptor);
    return OS_EOK;
}

// The hub that cannot disable a port, and the calls. g_disableSteps is how much of
// the removal was done at the last one.
static uuid_t       g_failDisable;
static unsigned int g_disables;
static uuid_t       g_disabledHub;
static uint8_t      g_disabledPort;
static size_t       g_disableSteps;

oserr_t
UsbHubDisablePort(uuid_t driverId, uuid_t hubId, uint8_t port)
{
    CHECK(UsbCoreHubsGet(hubId) != NULL && driverId == (hubId == TEST_CONTROLLER ? TEST_HOST : TEST_HUBS));
    g_disables++;
    g_disabledHub = hubId;
    g_disabledPort = port;
    g_disableSteps = strlen(g_steps);
    if (hubId == g_failDisable) {
        return OS_ETIMEOUT;
    }
    for (int i = 0; i < 16; i++) {
        if (g_plugs[i].HubId == hubId && g_plugs[i].Port == port) {
            g_plugs[i].Enabled = false;
        }
    }
    return OS_EOK;
}

enum USBTransferCode
UsbExecutePacket(
    UsbDeviceContext_t* context, uint8_t direction, uint8_t type, uint8_t valueLow, uint8_t valueHigh,
    uint16_t index, uint16_t length, void* buffer)
{
    CHECK(context->DeviceAddress == 0 && length == 8);
    ((usb_device_descriptor_t*)buffer)->MaxPacketSize = 64;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode UsbSetAddress(UsbDeviceContext_t* context, int address) { return USBTRANSFERCODE_SUCCESS; }

enum USBTransferCode
UsbGetDeviceDescriptor(UsbDeviceContext_t* context, usb_device_descriptor_t* descriptor)
{
    memset(descriptor, 0, sizeof(*descriptor));
    descriptor->Class = g_deviceClass;
    descriptor->ConfigurationCount = 1;
    descriptor->ProductId = g_product;
    // At SuperSpeed the field is an exponent, 512 bytes.
    descriptor->MaxPacketSize = g_speed >= USBSPEED_SUPER ? 9 : 64;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetStringDescriptor(UsbDeviceContext_t* context, size_t language, size_t index, mstring_t** result)
{
    CHECK(!"the test device has no strings");
    return USBTRANSFERCODE_STALL;
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(UsbDeviceContext_t* context, usb_device_configuration_t* configuration)
{
    memset(configuration, 0, sizeof(*configuration));
    configuration->base.ConfigurationValue = 1;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetConfigDescriptor(UsbDeviceContext_t* context, int index, usb_device_configuration_t* configuration)
{
    CHECK(!"there is no choice to make");
    return USBTRANSFERCODE_STALL;
}

void UsbFreeConfigDescriptor(usb_device_configuration_t* configuration) { (void)configuration; }

enum USBTransferCode
UsbSetConfiguration(UsbDeviceContext_t* context, int configuration)
{
    return g_configurationResult;
}

char* mstr_u8(mstring_t* string) { return NULL; }
void mstr_delete(mstring_t* string) { CHECK(string == NULL); }

oserr_t
DeviceRegister(
    _InOut_   Device_t*    device,
    _In_      unsigned int flags,
    _Out_Opt_ uuid_t*      deviceIdOut)
{
    // Every USB device is a child of the controller in deviced, also one behind a
    // hub. So deviced cannot check the order of a removal.
    uuid_t id = g_nextId++;
    (void)flags;
    CHECK(device->ParentId == TEST_CONTROLLER);
    device->Id = id;
    if (deviceIdOut != NULL) {
        *deviceIdOut = id;
    }
    return OS_EOK;
}

// Whether a device with this ID is still known to usbd, on any port of any hub.
static UsbPortDevice_t*
__FindDevice(
    _In_ uuid_t deviceId)
{
    for (uuid_t id = 1; id < 256; id++) {
        UsbHub_t* hub = UsbCoreHubsGet(id);
        for (int i = 0; hub != NULL && i < USB_MAX_PORTS; i++) {
            if (hub->Ports[i] != NULL && hub->Ports[i]->Device != NULL &&
                hub->Ports[i]->Device->DeviceId == deviceId) {
                return hub->Ports[i]->Device;
            }
        }
    }
    return NULL;
}

oserr_t
UsbDetachDevice(
    _In_ uuid_t                controllerId,
    _In_ UsbDeviceContext_t* context)
{
    UsbPortDevice_t* device = (UsbPortDevice_t*)context;

    CHECK(controllerId == TEST_CONTROLLER);
    if (device->DeviceId == UUID_INVALID) {
        return OS_EOK;
    }
    snprintf(g_steps + strlen(g_steps), sizeof(g_steps) - strlen(g_steps), "D%u ", device->DeviceId);

    // The record of a hub is gone before the hub is detached, and with it every
    // device behind it.
    CHECK(UsbCoreHubsGet(device->DeviceId) == NULL && __IsReserved(context->DeviceAddress));
    return device->DeviceId == g_failDetach ? OS_ETIMEOUT : OS_EOK;
}

oserr_t
DeviceUnregister(
    _In_ uuid_t       deviceId,
    _In_ unsigned int flags)
{
    snprintf(g_steps + strlen(g_steps), sizeof(g_steps) - strlen(g_steps), "U%u ", deviceId);
    CHECK(flags == (deviceId == g_failDetach ? 0 : DEVICE_UNREGISTER_FLAG_DMA_ENDED));
    for (int i = 0; i < g_removedCount; i++) {
        CHECK(g_removedIds[i] != deviceId);
    }
    CHECK(g_removedCount < 32);
    g_removedIds[g_removedCount++] = deviceId;
    return deviceId == g_failUnregister ? OS_ETIMEOUT : OS_EOK;
}

int
ctt_usbhost_configure_hub(
    gracht_client_t* client, struct gracht_message_context* context, const uuid_t device, const uint8_t address,
    const uint8_t ports, const uint16_t characteristics)
{
    return 0;
}

int
gracht_client_await_timeout(
    gracht_client_t* client, struct gracht_message_context* context, unsigned int flags, uint32_t timeoutMs)
{
    return 0;
}

int
gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    CHECK(!"the request was answered");
    return 0;
}

int
ctt_usbhost_configure_hub_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* status)
{
    *status = OS_EOK;
    return 0;
}

// ---------------------------------------------------------------------------
// The tests.
// ---------------------------------------------------------------------------
static void
__Start(void)
{
    Device_t* device = calloc(1, sizeof(Device_t));

    CHECK(device != NULL);
    memset(g_plugs, 0, sizeof(g_plugs));
    g_nextId = 100;
    g_product = 1;
    g_speed = USBSPEED_FULL;
    g_failDisable = UUID_INVALID;
    g_disables = 0;
    g_configurationResult = USBTRANSFERCODE_SUCCESS;
    g_failDetach = g_failUnregister = UUID_INVALID;
    g_steps[0] = '\0';
    g_removedCount = 0;
    g_errors = g_warnings = g_debugs = 0;
    device->Id = TEST_CONTROLLER;
    UsbCoreHubsInitialize();
    CHECK(UsbCoreControllerRegister(TEST_HOST, device, USBCONTROLLER_KIND_XHCI, 4) == OS_EOK);
}

static void
__End(void)
{
    if (UsbCoreControllerGet(TEST_CONTROLLER) != NULL) {
        CHECK(UsbCoreControllerUnregister(TEST_CONTROLLER) == OS_EOK);
    }
    CHECK(g_hubs.element_count == 0);
    UsbCoreHubsCleanup();
}

// Plugs a device in and lets usbd set it up. Returns its device ID.
static uuid_t
__AddDevice(
    _In_ uuid_t hubId,
    _In_ int    port)
{
    g_deviceClass = USB_CLASS_HID;
    __Plug(hubId, port);
    UsbCorePortEvent(hubId, (uint8_t)port);
    CHECK(__DeviceOn(hubId, port) != NULL);
    return __DeviceOn(hubId, port)->DeviceId;
}

static uuid_t
__AddHub(
    _In_ uuid_t parentId,
    _In_ int    port)
{
    uuid_t id;

    g_deviceClass = USB_CLASS_HUB;
    __Plug(parentId, port);
    UsbCorePortEvent(parentId, (uint8_t)port);
    CHECK(__DeviceOn(parentId, port) != NULL);
    id = __DeviceOn(parentId, port)->DeviceId;
    CHECK(UsbCoreHubsRegisterAndConfigure(parentId, id, TEST_HUBS, 4, 0) == OS_EOK);
    return id;
}

// The tree of most cases, with the device IDs:
//   root port 1: hub 100
//     port 1: device 101
//     port 2: hub 102
//       port 1: device 103
//     port 3: device 104
//   root port 2: device 105
#define TREE_REMOVED "D101 U101 D103 U103 D102 U102 D104 U104 D100 U100 "

static void
__AddTree(void)
{
    CHECK(__AddHub(TEST_CONTROLLER, 1) == 100);
    CHECK(__AddDevice(100, 1) == 101);
    CHECK(__AddHub(100, 2) == 102);
    CHECK(__AddDevice(102, 1) == 103);
    CHECK(__AddDevice(100, 3) == 104);
    CHECK(__AddDevice(TEST_CONTROLLER, 2) == 105);
    CHECK(__CountReserved() == 6 && g_hubs.element_count == 3 && g_errors == 0 && g_warnings == 0);
    g_steps[0] = '\0';
}

// Nothing of the pulled tree is left. The device on the other root port stays.
static void
__CheckTreeGone(void)
{
    CHECK(g_hubs.element_count == 1 && UsbCoreHubsGet(100) == NULL && UsbCoreHubsGet(102) == NULL);
    CHECK(__DeviceOn(TEST_CONTROLLER, 1) == NULL && __FindDevice(105) != NULL);
}

static void
__TestPull(void)
{
    size_t before = __sanitizer_get_current_allocated_bytes();

    // The children go first, the deepest one before its hub.
    __Start();
    __AddTree();
    __Unplug(TEST_CONTROLLER, 1);
    UsbCorePortEvent(TEST_CONTROLLER, 1);
    CHECK(strcmp(g_steps, TREE_REMOVED) == 0);
    __CheckTreeGone();
    CHECK(__CountReserved() == 1 && g_errors == 0 && g_warnings == 0);
    CHECK(UsbCoreHubsGet(TEST_CONTROLLER)->Ports[1]->Connected == 0);
    // Nothing is left on the port that could answer.
    CHECK(g_disables == 0);

    // A replugged hub is a new device, and its ports start empty. The addresses
    // are given out again.
    memset(g_plugs, 0, sizeof(g_plugs));
    __Plug(TEST_CONTROLLER, 2);
    CHECK(__AddHub(TEST_CONTROLLER, 1) == 106 && __AddDevice(106, 1) == 107);
    CHECK(__DeviceOn(TEST_CONTROLLER, 1)->Base.DeviceAddress == 1);
    CHECK(__DeviceOn(106, 1)->Base.DeviceAddress == 2 && __DeviceOn(106, 1)->Base.HubAddress == 1);

    // Only the inner hub is pulled. The outer one stays.
    CHECK(__AddHub(106, 2) == 108 && __AddDevice(108, 4) == 109);
    g_steps[0] = '\0';
    __Unplug(106, 2);
    UsbCorePortEvent(106, 2);
    CHECK(strcmp(g_steps, "D109 U109 D108 U108 ") == 0);
    CHECK(UsbCoreHubsGet(106) != NULL && UsbCoreHubsGet(108) == NULL && __DeviceOn(106, 1) != NULL);
    __End();
    CHECK(__sanitizer_get_current_allocated_bytes() == before);
    puts("usbd subtree: a pulled hub takes the devices behind it with it, the deepest first, "
         "and a new hub works passed");
}

// Every other way to a removal. Each takes the subtree as well.
static void
__TestOtherPaths(void)
{
    // The hub gave the port up.
    __Start();
    __AddTree();
    UsbCorePortError(TEST_CONTROLLER, 1);
    CHECK(strcmp(g_steps, TREE_REMOVED) == 0 && g_disables == 0);
    __CheckTreeGone();
    __End();

    // Another device is on the port. It is set up after the old tree is gone.
    __Start();
    __AddTree();
    __Unplug(TEST_CONTROLLER, 1);
    g_deviceClass = USB_CLASS_HID;
    __Plug(TEST_CONTROLLER, 1);
    UsbCorePortEvent(TEST_CONTROLLER, 1);
    CHECK(strcmp(g_steps, TREE_REMOVED) == 0 && g_hubs.element_count == 1);
    CHECK(__DeviceOn(TEST_CONTROLLER, 1)->DeviceId == 106 && __CountReserved() == 2);
    __End();

    // The controller goes, with everything on it.
    __Start();
    __AddTree();
    CHECK(UsbCoreControllerUnregister(TEST_CONTROLLER) == OS_EOK);
    CHECK(strcmp(g_steps, TREE_REMOVED "D105 U105 ") == 0 && g_hubs.element_count == 0);
    __End();

    // The hub driver takes its hub back. The device of the hub stays.
    __Start();
    __AddTree();
    UsbCoreHubsUnregister(100);
    CHECK(strcmp(g_steps, "D101 U101 D103 U103 D102 U102 D104 U104 ") == 0);
    CHECK(g_hubs.element_count == 1 && __DeviceOn(TEST_CONTROLLER, 1)->DeviceId == 100);
    UsbCoreHubsUnregister(100);
    __End();

    // A hub whose enumeration fails was never registered. The tree beside it is
    // left alone.
    __Start();
    __AddTree();
    g_deviceClass = USB_CLASS_HUB;
    g_configurationResult = USBTRANSFERCODE_STALL;
    __Plug(100, 4);
    UsbCorePortEvent(100, 4);
    CHECK(__DeviceOn(100, 4) == NULL && g_steps[0] == '\0' && g_hubs.element_count == 3);
    CHECK(__CountReserved() == 6 && g_errors == 1);
    __End();
    puts("usbd subtree: a port error, a replaced hub, the end of a controller, a hub that is taken back and a failed "
         "enumeration passed");
}

// A child that cannot be removed holds nothing but its own address.
static void
__TestFailures(void)
{
    static const uuid_t devices[] = { 101, 103, 102, 100 };

    for (int i = 0; i < 8; i++) {
        uuid_t  failing = devices[i / 2];
        uint8_t address;

        __Start();
        __AddTree();
        if (i % 2 == 0) {
            g_failDetach = failing;
        } else {
            g_failUnregister = failing;
        }
        address = __FindDevice(failing)->Base.DeviceAddress;
        __Unplug(TEST_CONTROLLER, 1);
        UsbCorePortEvent(TEST_CONTROLLER, 1);
        CHECK(strcmp(g_steps, TREE_REMOVED) == 0);
        __CheckTreeGone();
        CHECK(__CountReserved() == 2 && __IsReserved(address) && g_errors == 0 && g_warnings == i % 2);
        g_failDetach = g_failUnregister = UUID_INVALID;
        __End();
    }
    puts("usbd subtree: a device that is not let go holds its own address and nothing else passed");
}

// The records of the hubs lie in a hash table, and a removal moves them. The port
// event of a replaced hub goes on afterwards with the hub above it.
static void
__TestMovedRecord(void)
{
    UsbHub_t* before;

    __Start();
    // The place of a record is its ID modulo 16. Hub 107 has place 11, hub 121
    // place 9, and the root hub place 10.
    g_nextId = 107;
    CHECK(__AddHub(TEST_CONTROLLER, 1) == 107);
    g_nextId = 121;
    CHECK(__AddHub(TEST_CONTROLLER, 2) == 121);
    // Hub 137 wants place 9 as well and pushes the other two back by one.
    g_nextId = 137;
    CHECK(__AddHub(TEST_CONTROLLER, 3) == 137);
    before = UsbCoreHubsGet(TEST_CONTROLLER);

    // Hub 137 is replaced. The records move back, and the old place of the root
    // hub holds hub 107.
    __Unplug(TEST_CONTROLLER, 3);
    __Plug(TEST_CONTROLLER, 3);
    g_deviceClass = USB_CLASS_HID;
    UsbCorePortEvent(TEST_CONTROLLER, 3);
    CHECK(UsbCoreHubsGet(TEST_CONTROLLER) != before && before->DeviceId == 107);
    CHECK(__DeviceOn(TEST_CONTROLLER, 3)->DeviceId == 138);
    CHECK(__DeviceOn(TEST_CONTROLLER, 3)->Base.HubDeviceId == TEST_CONTROLLER);
    CHECK(g_errors == 0 && g_warnings == 0);
    __End();
    puts("usbd subtree: a replaced hub whose removal moves the record of the hub above it passed");
}

// Messages of a hub that was removed while they waited.
static void
__TestLateMessages(void)
{
    UsbController_t* controller;

    __Start();
    __AddTree();
    __Unplug(TEST_CONTROLLER, 1);
    UsbCorePortEvent(TEST_CONTROLLER, 1);
    g_debugs = 0;
    g_steps[0] = '\0';
    UsbCorePortEvent(100, 1);
    UsbCorePortError(100, 1);
    UsbCoreHubsUnregister(100);
    CHECK(g_errors == 0 && g_warnings == 0 && g_debugs == 2 && g_steps[0] == '\0');

    // The hub was pulled while its driver waited for the registration.
    CHECK(UsbCoreHubsRegisterAndConfigure(TEST_CONTROLLER, 100, TEST_HUBS, 4, 0) == OS_ENOENT);
    CHECK(UsbCoreHubsRegisterAndConfigure(100, 102, TEST_HUBS, 4, 0) == OS_ENOENT);
    CHECK(g_hubs.element_count == 1 && g_errors == 0);
    __End();

    // A port that could not be disabled. The mark goes up to the port of the hub,
    // and the next enumeration finds that port empty.
    __Start();
    __AddTree();
    controller = UsbCoreControllerGet(TEST_CONTROLLER);
    controller->EnumerationRecovery = (struct UsbEnumerationRecovery) {
        .HubDeviceId = 102, .HubDriverId = TEST_HUBS, .PortAddress = 3, .Pending = true
    };
    __Unplug(TEST_CONTROLLER, 1);
    UsbCorePortEvent(TEST_CONTROLLER, 1);
    CHECK(controller->EnumerationRecovery.Pending && controller->EnumerationRecovery.HubDeviceId == TEST_CONTROLLER);
    CHECK(controller->EnumerationRecovery.HubDriverId == TEST_HOST && controller->EnumerationRecovery.PortAddress == 1);
    CHECK(__AddDevice(TEST_CONTROLLER, 3) == 106 && !controller->EnumerationRecovery.Pending);

    // A hub whose controller is not known cannot be cleaned up and is left.
    CHECK(__AddHub(TEST_CONTROLLER, 1) == 107);
    UsbCoreHubsGet(107)->ControllerDeviceId = 99;
    UsbCoreHubsUnregister(107);
    CHECK(g_errors == 1 && UsbCoreHubsGet(107) != NULL);
    UsbCoreHubsGet(107)->ControllerDeviceId = TEST_CONTROLLER;
    __End();
    puts("usbd subtree: late messages of a removed hub, a pending port and a hub without a controller passed");
}

// The class driver of a device ends while the device is plugged in.
static void
__TestDriverEnded(void)
{
    size_t     before = __sanitizer_get_current_allocated_bytes();
    UsbPort_t* port;

    // A device behind the inner hub. Everything else stays.
    __Start();
    __AddTree();
    UsbCoreDriverEnded(103);
    CHECK(strcmp(g_steps, "D103 U103 ") == 0 && __FindDevice(103) == NULL && g_hubs.element_count == 3);
    CHECK(__CountReserved() == 5 && __FindDevice(102) != NULL);
    port = UsbCoreHubsGet(102)->Ports[1];
    CHECK(port->Device == NULL && port->Connected == 0 && port->Enabled == 0);

    // The device is pulled later. Its port is empty already.
    __Unplug(102, 1);
    UsbCorePortEvent(102, 1);
    CHECK(strcmp(g_steps, "D103 U103 ") == 0);

    // A new device in the port is set up, with a new ID.
    CHECK(__AddDevice(102, 1) == 106 && __CountReserved() == 6);

    // A hub goes with the devices behind it, the deepest first.
    g_steps[0] = '\0';
    UsbCoreDriverEnded(100);
    CHECK(strcmp(g_steps, "D101 U101 D106 U106 D102 U102 D104 U104 D100 U100 ") == 0);
    __CheckTreeGone();
    CHECK(UsbCoreHubsGet(TEST_CONTROLLER)->Ports[1]->Connected == 0);

    // The same driver served the hub behind it. That device is gone with the first
    // event. So is one that nobody knows, and one without an ID.
    g_steps[0] = '\0';
    g_debugs = 0;
    UsbCoreDriverEnded(102);
    UsbCoreDriverEnded(100);
    UsbCoreDriverEnded(999);
    CHECK(g_steps[0] == '\0' && g_debugs == 3 && g_hubs.element_count == 1);
    UsbCoreDriverEnded(UUID_INVALID);
    CHECK(g_steps[0] == '\0' && __FindDevice(105) != NULL);

    // Neither does an event without an ID touch a device that has none yet.
    __DeviceOn(TEST_CONTROLLER, 2)->DeviceId = UUID_INVALID;
    g_disables = 0;
    UsbCoreDriverEnded(UUID_INVALID);
    CHECK(__DeviceOn(TEST_CONTROLLER, 2) != NULL && UsbCoreHubsGet(TEST_CONTROLLER)->Ports[2]->Connected == 1);
    CHECK(g_steps[0] == '\0' && g_disables == 0 && __CountReserved() == 1);
    __DeviceOn(TEST_CONTROLLER, 2)->DeviceId = 105;
    CHECK(g_errors == 0 && g_warnings == 0);
    __End();

    // The event for the inner hub comes first.
    __Start();
    __AddTree();
    UsbCoreDriverEnded(102);
    CHECK(strcmp(g_steps, "D103 U103 D102 U102 ") == 0 && g_hubs.element_count == 2);
    UsbCoreDriverEnded(100);
    CHECK(strcmp(g_steps, "D103 U103 D102 U102 D101 U101 D104 U104 D100 U100 ") == 0);
    __CheckTreeGone();
    CHECK(g_errors == 0 && g_warnings == 0);
    __End();

    // Without the proof of the controller driver the address stays reserved.
    __Start();
    __AddTree();
    g_failDetach = 105;
    UsbCoreDriverEnded(105);
    CHECK(strcmp(g_steps, "D105 U105 ") == 0 && __FindDevice(105) == NULL && __CountReserved() == 6);
    g_failDetach = UUID_INVALID;
    __End();
    CHECK(__sanitizer_get_current_allocated_bytes() == before);
    puts("usbd subtree: a device whose driver has ended leaves the bus once, a hub with the devices behind it passed");
}

// A device whose driver has ended keeps its address while it is plugged in, so its
// port is disabled.
static void
__TestPortDisabled(void)
{
    struct UsbEnumerationRecovery* pending;
    UsbPort_t*                     port;

    // After the removal, on the hub the device is behind.
    __Start();
    __AddTree();
    UsbCoreDriverEnded(103);
    CHECK(g_disables == 1 && g_disabledHub == 102 && g_disabledPort == 1);
    CHECK(g_disableSteps == strlen("D103 U103 "));

    // The device is pulled and another one plugged in. The setup works as always.
    __Unplug(102, 1);
    UsbCorePortEvent(102, 1);
    CHECK(__AddDevice(102, 1) == 106);
    port = UsbCoreHubsGet(102)->Ports[1];
    CHECK(port->Connected == 1 && port->Enabled == 1 && g_disables == 1);

    // For a hub its own port is enough, after everything behind it is gone.
    g_steps[0] = '\0';
    UsbCoreDriverEnded(100);
    CHECK(g_disables == 2 && g_disabledHub == TEST_CONTROLLER && g_disabledPort == 1);
    CHECK(g_disableSteps == strlen(g_steps));

    // An event for a device that is gone disables nothing.
    UsbCoreDriverEnded(102);
    CHECK(g_disables == 2 && g_warnings == 0 && g_errors == 0);

    // A SuperSpeed port stays on.
    g_speed = USBSPEED_SUPER;
    CHECK(__AddDevice(TEST_CONTROLLER, 3) == 107);
    UsbCoreDriverEnded(107);
    CHECK(__FindDevice(107) == NULL && g_disables == 2 && g_warnings == 0);
    __End();

    // A port that cannot be disabled is kept, and no device is set up until it works.
    __Start();
    __AddTree();
    pending = &UsbCoreControllerGet(TEST_CONTROLLER)->EnumerationRecovery;
    g_failDisable = 102;
    UsbCoreDriverEnded(103);
    CHECK(g_disables == 1 && g_warnings == 1 && pending->Pending);
    CHECK(pending->HubDeviceId == 102 && pending->HubDriverId == TEST_HUBS && pending->PortAddress == 1);
    __Plug(TEST_CONTROLLER, 3);
    UsbCorePortEvent(TEST_CONTROLLER, 3);
    CHECK(__DeviceOn(TEST_CONTROLLER, 3) == NULL && g_disables == 2 && pending->Pending);

    // A second port finds the record in use. The record keeps the first one.
    g_failDisable = TEST_CONTROLLER;
    g_warnings = 0;
    UsbCoreDriverEnded(105);
    CHECK(g_disables == 3 && g_warnings == 1 && __FindDevice(105) == NULL);
    CHECK(pending->HubDeviceId == 102 && pending->PortAddress == 1);

    // The first one works now.
    g_failDisable = UUID_INVALID;
    UsbCorePortEvent(TEST_CONTROLLER, 3);
    CHECK(__DeviceOn(TEST_CONTROLLER, 3) != NULL && !pending->Pending && g_disables == 4);
    CHECK(g_disabledHub == 102 && g_disabledPort == 1);
    __End();

    // The device is pulled while its port still waits. That is enough.
    __Start();
    __AddTree();
    pending = &UsbCoreControllerGet(TEST_CONTROLLER)->EnumerationRecovery;
    g_failDisable = 102;
    UsbCoreDriverEnded(103);
    __Unplug(102, 1);
    CHECK(__AddDevice(102, 1) == 106 && !pending->Pending && g_disables == 1);
    __End();
    puts("usbd subtree: the port of a device whose driver has ended is disabled, not at SuperSpeed, and a port that "
         "cannot be disabled blocks the next setup passed");
}

// Ports far above 16, as the SuperSpeed root ports of an Intel controller are. The
// last port that fits is USB_MAX_PORTS - 1.
static void
__TestHighPorts(void)
{
    static const int ports[] = { 16, 25, USB_MAX_PORTS - 1 };
    uuid_t           hub;
    uuid_t           hubDeviceId;
    uuid_t           device;

    for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
        __Start();
        hub = __AddHub(TEST_CONTROLLER, ports[i]);
        CHECK(UsbCoreHubsGet(hub)->PortAddress == ports[i]);
        device = __AddDevice(hub, ports[i]);
        CHECK(UsbCoreHubsFindDevice(device, &hubDeviceId) == UsbCoreHubsGetPort(UsbCoreHubsGet(hub), (uint8_t)ports[i]));
        CHECK(hubDeviceId == hub && __CountReserved() == 2);

        // The hub goes, and the device behind it first.
        __Unplug(TEST_CONTROLLER, ports[i]);
        UsbCorePortEvent(TEST_CONTROLLER, (uint8_t)ports[i]);
        CHECK(!strcmp(g_steps, "D101 U101 D100 U100 ") && __CountReserved() == 0);
        CHECK(g_errors == 0 && g_warnings == 0);
        __End();
    }

    // The next port is refused with one error, and nothing is set up on it.
    __Start();
    g_deviceClass = USB_CLASS_HID;
    __Plug(TEST_CONTROLLER, USB_MAX_PORTS);
    UsbCorePortEvent(TEST_CONTROLLER, USB_MAX_PORTS);
    CHECK(g_errors == 1 && __CountReserved() == 0);
    __End();
    puts("usbd subtree: devices on ports above 16 are set up, found and removed passed");
}

int
main(void)
{
    __TestHighPorts();
    __TestDriverEnded();
    __TestPortDisabled();
    __TestPull();
    __TestOtherPaths();
    __TestFailures();
    __TestMovedRecord();
    __TestLateMessages();
    puts("usbd subtree tests passed");
    return 0;
}
