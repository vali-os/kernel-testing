// Exercise registration rollback and status propagation through the real usbd path,
// and the depth usbd tells a SuperSpeed hub (SET_HUB_DEPTH).
#include "../services/usbd/hubs.c"
#include "../librt/libds/hashtable.c"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static int g_errno;
int*
__errno(void)
{
    return &g_errno;
}

void*
dsalloc(
    _In_ size_t size)
{
    return malloc(size);
}

void
dsfree(
    _In_ void* memory)
{
    free(memory);
}

static UsbController_t g_controller;
static int g_step;
static int g_failure;
static oserr_t g_result;
// The hub the next registration is for: its address, its port count, and
// the SET_HUB_DEPTH request usbd sent to it, if any.
static uint8_t g_hubAddress = 5;
static uint8_t g_hubPorts = 4;
static int g_depthRequests;
static uint8_t g_depth;
static uint8_t g_depthAddress;
static enum USBTransferCode g_depthCode = USBTRANSFERCODE_SUCCESS;
static int g_errorLines;
// The requests usbd gave up, and whether the controller driver answers at all.
static int g_abandoned;
static bool g_neverAnswers;
static char g_errorText[256];

UsbController_t*
UsbCoreControllerGet(uuid_t deviceId)
{
    CHECK(deviceId == 10);
    return &g_controller;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
ctt_usbhost_configure_hub(
    gracht_client_t* client,
    struct gracht_message_context* context,
    const uuid_t device,
    const uint8_t address,
    const uint8_t ports,
    const uint16_t characteristics)
{
    CHECK(g_step++ == 0 && device == 10 && address == g_hubAddress && ports == g_hubPorts);
    CHECK(characteristics == 0x44);
    return g_failure == 1 ? -1 : 0;
}

// The wait must have a limit of 5 seconds. A failure of 2 is a wait that fails
// for another reason, and a failure of 6 an answer that is an error of the link.
int
gracht_client_await_timeout(
    gracht_client_t* client,
    struct gracht_message_context* context,
    unsigned int flags,
    uint32_t timeoutMs)
{
    CHECK(g_step++ == 1 && flags == GRACHT_AWAIT_ASYNC && timeoutMs == 5000);
    if (g_neverAnswers) {
        g_errno = ETIMEDOUT;
        return -1;
    }
    g_errno = ENOMEM;
    return g_failure == 2 ? -1 : 0;
}

int
gracht_client_get_status(
    gracht_client_t* client,
    struct gracht_message_context* context)
{
    CHECK(g_step == 2 && g_abandoned == 0);
    return g_failure == 6 ? GRACHT_MESSAGE_ERROR : GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(
    gracht_client_t* client,
    struct gracht_message_context* context)
{
    CHECK(g_step == 2);
    g_abandoned++;
    return 0;
}

int
ctt_usbhost_configure_hub_result(
    gracht_client_t* client,
    struct gracht_message_context* context,
    oserr_t* status)
{
    CHECK(g_step++ == 2);
    *status = g_result;
    return g_failure == 3 ? -1 : 0;
}

// The one request usbd sends to a hub itself: its depth. It is a class
// request to the device, host to device, without data, and it comes after
// the controller driver has taken the hub configuration.
enum USBTransferCode
UsbExecutePacket(
    usb_device_context_t* context,
    uint8_t direction,
    uint8_t type,
    uint8_t valueLow,
    uint8_t valueHigh,
    uint16_t index,
    uint16_t length,
    void* buffer)
{
    CHECK(g_step++ == 3);
    CHECK(direction == USBPACKET_DIRECTION_CLASS && type == 12);
    CHECK(valueHigh == 0 && index == 0 && length == 0 && buffer == NULL);
    g_depthRequests++;
    g_depth = valueLow;
    g_depthAddress = context->device_address;
    return g_depthCode;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorLines++;
        va_start(arguments, format);
        vsnprintf(g_errorText, sizeof(g_errorText), format, arguments);
        va_end(arguments);
    }
}

// Registers hub `deviceId`, which is the device on port 1 of hub `parentId`,
// and gives back the status. The device has the given address and speed.
static oserr_t
__RegisterBehind(
    uuid_t parentId,
    uuid_t deviceId,
    uint8_t address,
    enum USBSpeed speed,
    int ports)
{
    UsbHub_t* parent = UsbCoreHubsGet(parentId);
    UsbPortDevice_t* device;
    UsbPort_t* port;

    CHECK(parent != NULL);
    port = UsbCoreHubsGetPort(parent, 1);
    CHECK(port != NULL);
    if (port->Device == NULL) {
        port->Device = calloc(1, sizeof(UsbPortDevice_t));
        CHECK(port->Device != NULL);
    }
    device = port->Device;
    device->DeviceId = deviceId;
    device->Base.device_address = address;
    device->Base.speed = (uint8_t)speed;

    g_step = 0;
    g_abandoned = 0;
    g_failure = 0;
    g_result = OS_EOK;
    g_hubAddress = address;
    g_hubPorts = (uint8_t)ports;
    g_depthRequests = 0;
    g_depth = 0xFF;
    return UsbCoreHubsRegisterAndConfigure(parentId, deviceId, 343, ports, 0x44);
}

// Removes the hubs 41 to 47 and the device records of their ports.
static void
__RemoveChain(void)
{
    for (uuid_t id = 47; id >= 10; id--) {
        UsbHub_t* hub = UsbCoreHubsGet(id);
        if (hub == NULL) {
            continue;
        }
        if (hub->Ports[1] != NULL) {
            free(hub->Ports[1]->Device);
            free(hub->Ports[1]);
            hub->Ports[1] = NULL;
        }
        if (id != 10) {
            hashtable_remove(&g_hubs, &(struct UsbHub) { .DeviceId = id });
        }
    }
}

static void
__TestDepth(void)
{
    // The root hub of controller 10 names itself as its parent.
    struct UsbHub root = { .DeviceId = 10, .ParentHubDeviceId = 10, .ControllerDeviceId = 10 };
    uuid_t id;

    hashtable_set(&g_hubs, &root);

    // A SuperSpeed hub on a root port has depth 0. The request goes to the
    // hub itself, after the controller driver has the hub configuration.
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER, 4) == OS_EOK);
    CHECK(g_step == 4 && g_depthRequests == 1 && g_depth == 0 && g_depthAddress == 5);
    CHECK(UsbCoreHubsGet(41) != NULL);

    // A SuperSpeed hub behind it has depth 1, and so on down to depth 4,
    // which is the fifth hub in a row. A sixth cannot be named by a route
    // string and is refused without a request.
    for (id = 42; id <= 45; id++) {
        CHECK(__RegisterBehind(id - 1, id, (uint8_t)(id - 36), USBSPEED_SUPER, 4) == OS_EOK);
        CHECK(g_depthRequests == 1 && g_depth == id - 41 && g_depthAddress == id - 36);
    }
    g_errorLines = 0;
    CHECK(__RegisterBehind(45, 46, 10, USBSPEED_SUPER, 4) == OS_ENOTSUPPORTED);
    CHECK(g_depthRequests == 0 && g_step == 0 && UsbCoreHubsGet(46) == NULL && g_errorLines == 1);
    __RemoveChain();

    // The hubs are pulled and plugged in again the other way round. Each one is a
    // new device and is told where it sits now.
    CHECK(__RegisterBehind(10, 43, 6, USBSPEED_SUPER, 4) == OS_EOK);
    CHECK(g_depthRequests == 1 && g_depth == 0 && g_depthAddress == 6);
    CHECK(__RegisterBehind(43, 44, 5, USBSPEED_SUPER, 4) == OS_EOK);
    CHECK(g_depthRequests == 1 && g_depth == 1 && g_depthAddress == 5);
    __RemoveChain();

    // A hub at 10 Gbit/s gets its depth like one at 5 Gbit/s.
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER_PLUS, 4) == OS_EOK && g_depthRequests == 1 && g_depth == 0);
    __RemoveChain();

    // A USB 2 hub has no depth, wherever it sits.
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_HIGH, 4) == OS_EOK && g_depthRequests == 0 && g_step == 3);
    CHECK(__RegisterBehind(41, 42, 6, USBSPEED_FULL, 4) == OS_EOK && g_depthRequests == 0 && g_step == 3);
    __RemoveChain();

    // A hub that does not take its depth is not used: the registration
    // fails with one error line, and its record is removed.
    g_depthCode = USBTRANSFERCODE_STALL;
    g_errorLines = 0;
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER, 4) == OS_EDEVFAULT);
    CHECK(g_depthRequests == 1 && UsbCoreHubsGet(41) == NULL && g_errorLines == 1);
    g_depthCode = USBTRANSFERCODE_SUCCESS;

    // A SuperSpeed hub may have 15 ports. One more is refused before
    // anything is sent. A USB 2 hub has no such limit.
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER, 15) == OS_EOK && g_depthRequests == 1);
    __RemoveChain();
    g_errorLines = 0;
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER, 16) == OS_ENOTSUPPORTED);
    CHECK(g_step == 0 && g_depthRequests == 0 && UsbCoreHubsGet(41) == NULL && g_errorLines == 1);
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_HIGH, 16) == OS_EOK && g_step == 3);
    __RemoveChain();

    // The hub above is not registered: the depth cannot be worked out.
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_HIGH, 4) == OS_EOK);
    CHECK(UsbCoreHubsGet(41) != NULL);
    UsbCoreHubsGet(41)->ParentHubDeviceId = 99;
    g_errorLines = 0;
    CHECK(__RegisterBehind(41, 42, 6, USBSPEED_SUPER, 4) == OS_ENOENT);
    CHECK(g_depthRequests == 0 && g_step == 0 && UsbCoreHubsGet(42) == NULL && g_errorLines == 1);
    __RemoveChain();
    hashtable_remove(&g_hubs, &(struct UsbHub) { .DeviceId = 10 });
    puts("USB hub depth: 0 on a root port, one more per hub down to 4, none for a USB 2 hub, a failing request "
         "and more than 15 ports refuse the hub passed");
}

// The controller driver never answers. The wait ends after its limit, the
// request is given up so a late answer is dropped, the record of the hub is
// removed, and no depth is sent. The hub can be registered again afterwards.
static void
__TestNoAnswer(void)
{
    struct UsbHub root = { .DeviceId = 10, .ParentHubDeviceId = 10, .ControllerDeviceId = 10 };

    hashtable_set(&g_hubs, &root);
    g_neverAnswers = true;
    g_errorLines = 0;
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER, 4) == OS_ETIMEOUT);
    CHECK(g_step == 2 && g_abandoned == 1 && g_depthRequests == 0);
    CHECK(UsbCoreHubsGet(41) == NULL && UsbCoreHubsGet(10) != NULL);
    CHECK(g_errorLines == 1 && strstr(g_errorText, "the controller driver did not answer in time") != NULL);

    g_neverAnswers = false;
    CHECK(__RegisterBehind(10, 41, 5, USBSPEED_SUPER, 4) == OS_EOK);
    CHECK(g_abandoned == 0 && g_depthRequests == 1 && UsbCoreHubsGet(41) != NULL);
    __RemoveChain();
    hashtable_remove(&g_hubs, &(struct UsbHub) { .DeviceId = 10 });
    puts("USB hub registration: a controller driver that never answers ends the wait after 5 seconds passed");
}

int
main(void)
{
    UsbPortDevice_t device = { .DeviceId = 41, .Base.device_address = 5 };
    UsbPort_t port = { .Device = &device, .Address = 1 };
    struct UsbHub parent = { .DeviceId = 10, .ControllerDeviceId = 10 };
    int i;
    oserr_t status;

    parent.Ports[0] = &port;
    UsbCoreHubsInitialize();
    hashtable_set(&g_hubs, &parent);
    for (i = 0; i < 7; i++) {
        g_step = 0;
        g_abandoned = 0;
        g_failure = i;
        g_result = i == 4 ? OS_ETIMEOUT : i == 5 ? OS_EDEVFAULT : OS_EOK;
        status = UsbCoreHubsRegisterAndConfigure(10, 41, 343, 4, 0x44);
        CHECK(status == (i == 0 ? OS_EOK : i < 4 || i == 6 ? OS_EUNKNOWN : g_result));
        CHECK(g_step == (i > 0 && i < 4 ? i : i == 6 ? 2 : 3));
        // Only a request without a usable answer is given up.
        CHECK(g_abandoned == (i == 2 || i == 6 ? 1 : 0));
        CHECK((UsbCoreHubsGet(41) != NULL) == (i == 0));
        CHECK(UsbCoreHubsGet(10) != NULL);
        hashtable_remove(&g_hubs, &(struct UsbHub) { .DeviceId = 41 });
    }
    g_step = 0;
    device.Base.device_address = 0;
    CHECK(UsbCoreHubsRegisterAndConfigure(10, 41, 343, 4, 0x44) == OS_ENOENT);
    CHECK(g_step == 0 && UsbCoreHubsGet(41) == NULL);
    hashtable_remove(&g_hubs, &(struct UsbHub) { .DeviceId = 10 });
    device.Base.device_address = 5;
    __TestDepth();
    __TestNoAnswer();
    hashtable_destroy(&g_hubs);
    puts("USB hub registration: command result, transport errors and rollback passed");
    return 0;
}
