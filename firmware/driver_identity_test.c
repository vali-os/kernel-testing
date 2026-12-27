// Reuse the registry, discovery, transport stubs and lock checks from the platform suite.
#define main __PlatformTestMain
#include "platform_device_test.c"
#undef main
#ifndef REQUESTS_SOURCE
#define REQUESTS_SOURCE "../../services/deviced/core/requests.c"
#endif
static oserr_t __TestIoctl(uint64_t principal, uuid_t deviceId, enum OSIOCtlRequest request,
                           void* buffer, size_t length);
static int __TestIoctlReply(struct gracht_message* message, uint8_t* in, uint32_t count, oserr_t result);
#define DmHandleIoctl __TestIoctl
#define sys_device_ioctl_response __TestIoctlReply
#include REQUESTS_SOURCE
#undef DmHandleIoctl
#undef sys_device_ioctl_response

// Protocol events: deviced broadcasts each protocol a driver announces, and
// answers a query with one event per device that serves the protocol. The
// doubles record the device and the protocol ID of each event.
static uuid_t       g_protocolDevices[8];
static uint16_t     g_protocolIds[8];
static unsigned int g_protocolEvents;
static unsigned int g_protocolBroadcasts;

static void
__RecordProtocolEvent(uuid_t deviceId, uint16_t protocolId)
{
    CHECK(g_protocolEvents < sizeof(g_protocolIds) / sizeof(g_protocolIds[0]));
    g_protocolDevices[g_protocolEvents] = deviceId;
    g_protocolIds[g_protocolEvents] = protocolId;
    g_protocolEvents++;
}

gracht_server_t* __crt_get_service_server(void) { return NULL; }

// requests.c holds the table of the processd events, so the cleanup after a
// driver's exit is linked. Its tests are in deviced_shutdown_test.c, and no
// driver exit reaches this test.
int usched_job_sleep(const struct timespec* until) { (void)until; CHECK(0); return -1; }
int sys_device_event_device_update_all(gracht_server_t* server, const uuid_t deviceId, const uint8_t connected)
{ (void)server; (void)deviceId; (void)connected; CHECK(0); return -1; }
int sys_device_event_driver_ended_single(gracht_server_t* server, const gracht_conn_t client, const uuid_t deviceId)
{ (void)server; (void)client; (void)deviceId; CHECK(0); return -1; }
int gracht_server_register_client(const struct gracht_message* message) { (void)message; return 0; }

int
sys_device_event_protocol_device_all(gracht_server_t* server, const uuid_t deviceId,
                                     const uuid_t driverId, const uint16_t protocolId)
{
    (void)server;
    CHECK(driverId == 600);
    g_protocolBroadcasts++;
    __RecordProtocolEvent(deviceId, protocolId);
    return 0;
}

int
sys_device_event_protocol_device_single(gracht_server_t* server, const gracht_conn_t client,
                                        const uuid_t deviceId, const uuid_t driverId,
                                        const uint16_t protocolId)
{
    (void)server;
    CHECK(client == 77 && driverId == 600);
    __RecordProtocolEvent(deviceId, protocolId);
    return 0;
}

// Input requests: the handler sees the request body, which carries selectors
// such as a supply name, and the reply carries the handler's answer.
static uint8_t      g_ioctlSeen[8];
static uint8_t      g_ioctlReply[8];
static uint32_t     g_ioctlReplyCount;
static oserr_t      g_ioctlReplyResult;
static unsigned int g_ioctlHandled;

static oserr_t
__TestIoctl(uint64_t principal, uuid_t deviceId, enum OSIOCtlRequest request, void* buffer, size_t length)
{
    CHECK(principal == 7 && deviceId == 3 && length == sizeof(g_ioctlSeen));
    CHECK(request == OSIOCTLREQUEST_SUPPLY_CONTROL);
    g_ioctlHandled++;
    memcpy(g_ioctlSeen, buffer, length);
    ((uint8_t*)buffer)[0] = 0xEE;
    return OS_EOK;
}

static int
__TestIoctlReply(struct gracht_message* message, uint8_t* in, uint32_t count, oserr_t result)
{
    (void)message;
    CHECK(count <= sizeof(g_ioctlReply));
    if (count != 0) {
        memcpy(g_ioctlReply, in, count);
    }
    g_ioctlReplyCount = count;
    g_ioctlReplyResult = result;
    return 0;
}

static void
__InputRequest(void)
{
    const uint8_t         body[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    struct gracht_message message = { 0 };

    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 7;
    sys_device_ioctl_invocation(&message, 3, OSIOCTLREQUEST_SUPPLY_CONTROL, body, sizeof(body));
    CHECK(g_ioctlHandled == 1 && g_ioctlReplyResult == OS_EOK);
    CHECK(!memcmp(g_ioctlSeen, body, sizeof(body)));
    CHECK(g_ioctlReplyCount == sizeof(body) && g_ioctlReply[0] == 0xEE && g_ioctlReply[7] == 8);

    // An input request is answered in its own body. An empty body has no room
    // for an answer, so it is refused before any handler sees it.
    sys_device_ioctl_invocation(&message, 3, OSIOCTLREQUEST_SUPPLY_CONTROL, body, 0);
    CHECK(g_ioctlHandled == 1);
    CHECK(g_ioctlReplyResult == OS_EINVALPARAMS && g_ioctlReplyCount == 0);
}

// Two protocol IDs with the same low byte (0xC7) and different high bytes.
// The first is the service ID of the input contract. Both are 16 bits wide
// in the contracts, so deviced must keep them apart.
#define __PROTOCOL_INPUT 0x61C7
#define __PROTOCOL_OTHER 0x62C7

// A device in the registry whose driver has the IPC handle 600.
static uuid_t
__ProtocolDevice(void)
{
    Device_t* device = calloc(1, sizeof(*device));
    uuid_t    id;

    CHECK(device != NULL);
    device->Length = sizeof(*device);
    device->ParentId = UUID_INVALID;
    device->Identification.Description = strdup("protocol test device");
    CHECK(DmDeviceCreate(device, 0, 0, &id) == OS_EOK);
    DmDeviceFindLocked(id)->DriverId = 600;
    return id;
}

// Asks deviced for the devices of a protocol, the way a client does, and
// returns how many events came back. Every event must carry the protocol
// that was asked for.
static unsigned int
__QueryProtocol(uint16_t protocolId)
{
    struct gracht_message message = { 0 };

    message.client = 77;
    g_protocolEvents = 0;
    sys_device_get_devices_by_protocol_invocation(&message, protocolId);
    for (unsigned int i = 0; i < g_protocolEvents; i++) {
        CHECK(g_protocolIds[i] == protocolId);
    }
    return g_protocolEvents;
}

// Protocol IDs are the full 16-bit service IDs of the contracts. Two IDs that
// share the low byte must stay apart in the registry, in the broadcast and in
// the answer to a query.
static void
__TestProtocolIds(void)
{
    uuid_t inputId = __ProtocolDevice();
    uuid_t otherId = __ProtocolDevice();
    uuid_t bothId = __ProtocolDevice();

    // The drivers announce through the event handler of requests.c. A device
    // may serve both protocols: the second is not a copy of the first.
    __OnDeviceProtocol(NULL, NULL, inputId, "input", __PROTOCOL_INPUT);
    __OnDeviceProtocol(NULL, NULL, otherId, "other", __PROTOCOL_OTHER);
    __OnDeviceProtocol(NULL, NULL, bothId, "input", __PROTOCOL_INPUT);
    __OnDeviceProtocol(NULL, NULL, bothId, "other", __PROTOCOL_OTHER);
    CHECK(g_protocolBroadcasts == 4 && g_protocolEvents == 4);
    CHECK(g_protocolDevices[0] == inputId && g_protocolIds[0] == __PROTOCOL_INPUT);
    CHECK(g_protocolDevices[1] == otherId && g_protocolIds[1] == __PROTOCOL_OTHER);
    CHECK(g_protocolDevices[2] == bothId && g_protocolIds[2] == __PROTOCOL_INPUT);
    CHECK(g_protocolDevices[3] == bothId && g_protocolIds[3] == __PROTOCOL_OTHER);

    // The same announcement twice is ignored.
    __OnDeviceProtocol(NULL, NULL, bothId, "other", __PROTOCOL_OTHER);
    CHECK(g_protocolBroadcasts == 4);

    CHECK(__QueryProtocol(__PROTOCOL_INPUT) == 2);
    CHECK(g_protocolDevices[0] == inputId && g_protocolDevices[1] == bothId);
    CHECK(__QueryProtocol(__PROTOCOL_OTHER) == 2);
    CHECK(g_protocolDevices[0] == otherId && g_protocolDevices[1] == bothId);

    // The low byte alone names no protocol.
    CHECK(__QueryProtocol(__PROTOCOL_INPUT & 0xFF) == 0);

    CHECK(DmDeviceDestroy(bothId) == OS_EOK);
    CHECK(DmDeviceDestroy(otherId) == OS_EOK);
    CHECK(DmDeviceDestroy(inputId) == OS_EOK);
}

static struct __DmDriver* g_startingDriver;
static uuid_t            g_startingDevice;

static void
__Notify(
    _In_ struct __DmDriver* driver,
    _In_ int                source,
    _In_ uint64_t           principal,
    _In_ uuid_t             endpoint)
{
    struct gracht_message message = { 0 };

    message.security.source = source;
    message.security.principal = principal;
    sys_device_notify_invocation(&message, driver->Id, endpoint);
}

static void
__ReadyAtSpawnPublication(void)
{
    // Deliver a ready message at the first unlock after spawn. The spawn stub
    // checks that discovery held its lock throughout the RPC. Both identity
    // fields must be visible before this waiting notification can run.
    g_discoveryUnlockHook = NULL;
    CHECK(g_depth == 0);
    CHECK(g_startingDriver->Process == 99);
    CHECK(g_startingDriver->Principal == 0x123456780000002aULL);
    CHECK(g_startingDriver->State == DmDriverState_LOADING);
    CHECK(DmDeviceFindLocked(g_startingDevice)->DriverPrincipal == 0);
    __Notify(g_startingDriver, GRACHT_SECURITY_KERNEL, g_startingDriver->Principal, 500);
}

int
main(void)
{
    struct DmPublicationGroup group = { 0 };
    struct __DmDriver*       driver;
    struct __DmDriver*       unstarted;
    struct __DmDriver*       failed;
    DmDevice_t*       device;
    struct gracht_message    message = { 0 };
    uuid_t                   deviceId = UUID_INVALID;
    uuid_t                   lateId = UUID_INVALID;
    uuid_t                   secondId = UUID_INVALID;
    struct DmPublicationGroup second = { 0 };
    char                     diagnostic[256];
    unsigned int             deliveries;
    unsigned int             spawns;

    DmDevicesInitialize();
    usched_mtx_init(&g_driversLock, USCHED_MUTEX_PLAIN);
    __InputRequest();
    __TestProtocolIds();
    driver = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x5678\n", "verified", 0);
    unstarted = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x9999\n", "unstarted", 0);
    __RegisterMatchingBus(&group, 0x5678, &deviceId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);

    __Notify(driver, GRACHT_SECURITY_KERNEL, 42, 500);
    CHECK(driver->State == DmDriverState_NOTLOADED && driver->Handle == UUID_INVALID);
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    device = DmDeviceFindLocked(deviceId);
    CHECK(driver->State == DmDriverState_LOADING && g_spawns == 1);
    CHECK(device->DriverId == UUID_INVALID && device->DriverPrincipal == 0);

    // Kernel credentials, driver selection and all 64 principal bits matter.
    __Notify(driver, GRACHT_SECURITY_NONE, driver->Principal, 500);
    __Notify(driver, GRACHT_SECURITY_KERNEL, 0, 500);
    __Notify(driver, GRACHT_SECURITY_KERNEL, (uint32_t)driver->Principal, 500);
    __Notify(driver, GRACHT_SECURITY_KERNEL, driver->Process, 500);
    __Notify(driver, GRACHT_SECURITY_KERNEL, 500, 500);
    __Notify(unstarted, GRACHT_SECURITY_KERNEL, driver->Principal, 500);
    __Notify(driver, GRACHT_SECURITY_KERNEL, driver->Principal, UUID_INVALID);
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = driver->Principal;
    sys_device_notify_invocation(&message, UUID_INVALID, 500);
    CHECK(driver->State == DmDriverState_LOADING && driver->Handle == UUID_INVALID);
    CHECK(device->DriverId == UUID_INVALID && device->DriverPrincipal == 0);
    CHECK(g_deliveries == 0 && g_subscriptions == 0);

    __Notify(driver, GRACHT_SECURITY_KERNEL, driver->Principal, 500);
    CHECK(driver->State == DmDriverState_AVAILABLE && driver->Handle == 500);
    CHECK(driver->Process == 99 && device->DriverId == 500);
    CHECK(device->DriverPrincipal == 0x123456780000002aULL);
    CHECK(g_deliveries == 1 && g_subscriptions == 1);
    __Notify(driver, GRACHT_SECURITY_KERNEL, driver->Principal, 500);
    __Notify(driver, GRACHT_SECURITY_KERNEL, driver->Principal, 501);
    __Notify(driver, GRACHT_SECURITY_KERNEL, driver->Principal + 1, 500);
    CHECK(driver->Handle == 500 && device->DriverPrincipal == driver->Principal);
    CHECK(g_deliveries == 1 && g_subscriptions == 1);
    CHECK(DmPublicationRemove(&group) == OS_EOK);

    // Uncertain sends preserve the assignment and must not trigger a retry.
    __RegisterMatchingBus(&group, 0x5678, &lateId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
    g_failSend = 1;
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    device = DmDeviceFindLocked(lateId);
    CHECK(device->DriverId == 500 && device->DriverPrincipal == driver->Principal);
    deliveries = g_deliveries;
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == deliveries);
    CHECK(device->DriverId == 500 && device->DriverPrincipal == driver->Principal);
    CHECK(DmPublicationRemove(&group) == OS_EOK);

    // Readiness queued during spawn runs only after identity publication.
    __RegisterMatchingBus(&group, 0x9999, &deviceId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
    g_startingDriver = unstarted;
    g_startingDevice = deviceId;
    g_discoveryUnlockHook = __ReadyAtSpawnPublication;
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    CHECK(unstarted->State == DmDriverState_AVAILABLE);
    CHECK(DmDeviceFindLocked(deviceId)->DriverPrincipal == unstarted->Principal);
    CHECK(DmPublicationRemove(&group) == OS_EOK);

    // An uncertain spawn is unavailable even when a sender guesses its ID.
    failed = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x1111\n", "lost-reply", 0);
    __RegisterMatchingBus(&group, 0x1111, &deviceId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
    g_failSpawn = 1;
    g_diagnosticCount = 0;
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "__SpawnDriver: driver 3 remains unavailable; spawn attempt requires cleanup"));
    spawns = g_spawns;
    deliveries = g_deliveries;
    g_diagnosticCount = 0;
    DmDeviceRefreshDrivers();
    DmDeviceRefreshDrivers();
    __Notify(failed, GRACHT_SECURITY_KERNEL, driver->Principal, 700);
    CHECK(g_spawns == spawns && g_deliveries == deliveries);
    CHECK(failed->Process == UUID_INVALID && failed->Principal == 0);
    CHECK(failed->State == DmDriverState_FAILED && failed->Handle == UUID_INVALID);

    // Retries of the same device are refused and leave it without a driver.
    CHECK(failed->Devices.count == 0);
    CHECK(DmDeviceFindLocked(deviceId)->DriverPrincipal == 0);
    CHECK(DmDeviceFindLocked(deviceId)->State == DmDeviceNoDriver);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDriverFind: driver %u for device %u could not be started earlier", failed->Id, deviceId);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));

    // A second device that matches the driver is refused too. It is not
    // queued, no second process is started, and it stays without a driver.
    __RegisterMatchingBus(&second, 0x1111, &secondId);
    CHECK(DmPublicationFinish(&second) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&second) == OS_EOK);
    g_diagnosticCount = 0;
    CHECK(DmPublicationEnableBinding(&second) == OS_EOK);
    CHECK(g_spawns == spawns && g_deliveries == deliveries);
    CHECK(failed->State == DmDriverState_FAILED && failed->Devices.count == 0);
    CHECK(DmDeviceFindLocked(secondId)->State == DmDeviceNoDriver);
    CHECK(DmDeviceFindLocked(secondId)->DriverPrincipal == 0);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDriverFind: driver %u for device %u could not be started earlier", failed->Id, secondId);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    CHECK(DmPublicationRemove(&second) == OS_EOK);
    CHECK(DmPublicationRemove(&group) == OS_EOK);

    while (g_drivers.head != NULL) {
        driver = g_drivers.head->value;
        CHECK(driver->Devices.count == 0);
        list_remove(&g_drivers, &driver->ListHeader);
        __DestroyTestDriver(driver);
    }
    CHECK(g_devices.count == 0 && g_depth == 0);
    puts("Driver identity: authenticated readiness, publication ordering, duplicates, lost replies and 16-bit protocol IDs passed");
    return 0;
}
