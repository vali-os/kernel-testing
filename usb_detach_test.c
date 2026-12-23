// Exercise production libusb routing with distinct device and driver handles.
#include "../librt/libusb/functions.c"
#include <stdio.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("line %d: %s\n", __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

static unsigned int g_calls;
static unsigned int g_waits;
static unsigned int g_results;
static int g_disable;
static int g_transportFailure;
static oserr_t g_detachStatus = OS_EOK;
static uint32_t g_detachTimeout;
static int g_abandons;
static uint8_t g_detachAddress;
static int g_errno;

int* __errno(void) { return &g_errno; }

int gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)context;
    CHECK(client == GetGrachtClient() && (g_transportFailure == 2 || g_transportFailure == 4));
    g_abandons++;
    return 0;
}

int ctt_usbhub_disable_port(gracht_client_t* client,
    struct gracht_message_context* context, uuid_t deviceId, uint8_t port)
{
    struct vali_link_message* message = (struct vali_link_message*)context;
    CHECK(client == GetGrachtClient());
    CHECK(message->address.Data.GlobalHandleID == 91 && deviceId == 24 && port == 3);
    g_calls++;
    return g_transportFailure == 1 ? -1 : 0;
}

int ctt_usbhub_disable_port_result(gracht_client_t* client,
    struct gracht_message_context* context, oserr_t* result)
{
    (void)context;
    CHECK(client == GetGrachtClient() && g_waits == 1);
    if (g_transportFailure == 3) return -1;
    *result = g_disable ? OS_ETIMEOUT : OS_EOK;
    g_results++;
    return 0;
}

int ctt_usbhub_query_port(gracht_client_t* client,
    struct gracht_message_context* context, uuid_t deviceId, uint8_t port)
{ return ctt_usbhub_disable_port(client, context, deviceId, port); }
int ctt_usbhub_reset_port(gracht_client_t* client,
    struct gracht_message_context* context, uuid_t deviceId, uint8_t port)
{ return ctt_usbhub_disable_port(client, context, deviceId, port); }
int ctt_usbhub_query_port_result(gracht_client_t* client,
    struct gracht_message_context* context, oserr_t* status, uint8_t* descriptor, uint32_t* length)
{
    (void)descriptor; (void)length;
    return ctt_usbhub_disable_port_result(client, context, status);
}
int ctt_usbhub_reset_port_result(gracht_client_t* client,
    struct gracht_message_context* context, oserr_t* status, uint8_t* descriptor, uint32_t* length)
{ return ctt_usbhub_query_port_result(client, context, status, descriptor, length); }

gracht_client_t*
GetGrachtClient(void)
{
    return (gracht_client_t*)1;
}

int
ctt_usbhost_device_detach(
    _In_ gracht_client_t*              client,
    _In_ struct gracht_message_context* context,
    _In_ uuid_t                        controllerDeviceId,
    _In_ uint8_t                       hubAddress,
    _In_ uint8_t                       portAddress,
    _In_ uint8_t                       deviceAddress)
{
    struct vali_link_message* message = (struct vali_link_message*)context;

    CHECK(client == GetGrachtClient());
    CHECK(message->address.Type == IPC_ADDRESS_HANDLE);
    CHECK(message->address.Data.GlobalHandleID == 73);
    CHECK(controllerDeviceId == 10);
    CHECK(hubAddress == 2 && portAddress == 3 && deviceAddress == g_detachAddress);
    g_calls++;
    return g_transportFailure == 1 ? -1 : 0;
}

// The hub and detach requests wait with a time limit. Only the waits of
// transfer requests, which this test does not make, have no limit.
int
gracht_client_await(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                  flags)
{
    (void)client; (void)context; (void)flags;
    abort();
}

int
gracht_client_await_timeout(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                  flags,
    _In_ uint32_t                      timeoutMs)
{
    (void)context;
    CHECK(client == GetGrachtClient());
    CHECK(flags == GRACHT_AWAIT_ASYNC && g_calls == 1 && timeoutMs != 0);
    g_waits++;
    g_detachTimeout = timeoutMs;
    if (g_transportFailure == 4) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (g_transportFailure == 2) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int
ctt_usbhost_device_detach_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                      result)
{
    (void)context;
    CHECK(client == GetGrachtClient() && g_waits == 1);
    if (g_transportFailure == 3) {
        return -1;
    }
    *result = g_detachStatus;
    g_results++;
    return 0;
}

int
main(void)
{
    usb_device_context_t device = { 0 };
    USBPortDescriptor_t port;
    int stage;

    device.controller_device_id = 10;
    device.controller_driver_id = 73;
    device.hub_address = 2;
    device.port_address = 3;

    // A device that never got an address is detached too, so an xHCI
    // controller frees the slot it set up for the first request.
    CHECK(UsbDetachDevice(10, &device) == OS_EOK);
    CHECK(g_calls == 1 && g_waits == 1 && g_results == 1);

    g_calls = g_waits = g_results = 0;
    device.device_address = 7;
    g_detachAddress = 7;
    CHECK(UsbDetachDevice(10, &device) == OS_EOK);
    CHECK(g_calls == 1 && g_waits == 1 && g_results == 1);

    // The controller driver answers when the detach is complete, so the wait
    // is long. Its answer goes to the caller as it is.
    CHECK(g_detachTimeout == 20000);
    g_calls = g_waits = g_results = 0;
    g_detachStatus = OS_EDEVFAULT;
    CHECK(UsbDetachDevice(10, &device) == OS_EDEVFAULT);
    g_detachStatus = OS_EOK;

    // A request that cannot be sent, a wait that fails and an answer that
    // cannot be read prove nothing. After a time out the request is given up,
    // so the IPC client drops an answer that comes later: its message ID is
    // never used again.
    for (stage = 1; stage <= 4; stage++) {
        g_transportFailure = stage;
        g_calls = g_waits = g_results = 0;
        g_abandons = 0;
        CHECK(UsbDetachDevice(10, &device) == (stage == 4 ? OS_ETIMEOUT : OS_EUNKNOWN));
        CHECK(g_results == 0 && g_abandons == (stage == 2 || stage == 4 ? 1 : 0));
    }
    g_transportFailure = 0;
    g_abandons = 0;
    for (stage = 1; stage <= 3; stage++) {
        g_transportFailure = stage;
        g_calls = g_waits = g_results = 0;
        CHECK(UsbHubDisablePort(91, 24, 3) == OS_EUNKNOWN);
        g_calls = g_waits = g_results = 0;
        CHECK(UsbHubQueryPort(91, 24, 3, &port) == OS_EUNKNOWN);
        g_calls = g_waits = g_results = 0;
        CHECK(UsbHubResetPort(91, 24, 3, &port) == OS_EUNKNOWN);
    }
    g_transportFailure = 0;
    CHECK(g_abandons == 3);
    g_calls = g_waits = g_results = 0;
    CHECK(UsbHubDisablePort(91, 24, 3) == OS_EOK);
    CHECK(g_calls == 1 && g_waits == 1 && g_results == 1);
    g_calls = g_waits = g_results = 0;
    g_disable = 1;
    CHECK(UsbHubDisablePort(91, 24, 3) == OS_ETIMEOUT);
    CHECK(g_calls == 1 && g_waits == 1 && g_results == 1);
    puts("USB detach: driver IPC destination, controller identity, unaddressed detach and timed waits passed");
    return 0;
}
