// Host test for the port handling of the USB hub driver
// (modules/serial/usb/hub), for USB 2 hubs and for SuperSpeed hubs.
//
// The driver's files are built as they are. Below them stands a model of a
// hub: it answers the requests the driver makes (port status, set and clear
// feature) and plays a reset as it is set up to. The cases check how a port
// status is read for each kind of hub, how a reset runs and which reset is
// chosen, which change bits are cleared, how an over-current is handled, how
// a port is disabled, and what the driver tells the USB stack.
#define __need_minmax
#include <threads.h>
static int __TestSleep(const struct timespec*, struct timespec*);
#define thrd_sleep __TestSleep
#include "../modules/serial/usb/hub/port-status.c"
#include "../modules/serial/usb/hub/functions.c"
#include "../modules/serial/usb/hub/hub.c"
#include "../modules/serial/usb/hub/main.c"
#undef thrd_sleep
#include <stdarg.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_HUB_ID 30
#define TEST_PORTS  4

// Status words of a SuperSpeed port: connected, enabled and powered with the
// link in U0, the same with a failed link, and an empty port.
#define SS_STATUS_ACTIVE   (HUB_PORT_STATUS_CONNECTED | HUB_PORT_STATUS_ENABLED | HUB_SS_PORT_STATUS_POWER)
#define SS_STATUS_LINK(l)  ((uint16_t)((l) << 5))
#define SS_STATUS_INACTIVE (HUB_PORT_STATUS_CONNECTED | HUB_SS_PORT_STATUS_POWER | SS_STATUS_LINK(HUB_LINK_SS_INACTIVE))
#define SS_STATUS_EMPTY    (HUB_SS_PORT_STATUS_POWER | SS_STATUS_LINK(HUB_LINK_RX_DETECT))

// ---------------------------------------------------------------------------
// Logging.
// ---------------------------------------------------------------------------
static char g_logText[8192];
static int  g_warnings;
static int  g_errors;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    char    line[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (strlen(g_logText) + strlen(line) + 2 < sizeof(g_logText)) {
        strcat(g_logText, line);
        strcat(g_logText, "\n");
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    } else if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

// ---------------------------------------------------------------------------
// The model of a hub port.
// ---------------------------------------------------------------------------

// What a reset does to the port once it is done.
struct ResetOutcome {
    // The reset bit stays set for this many status reads. A negative value
    // keeps it set for good.
    int      Polls;
    uint16_t Status;
    uint16_t Change;
};

// The requests the driver made, in order.
enum Request {
    REQUEST_GET_STATUS,
    REQUEST_HOT_RESET,
    REQUEST_WARM_RESET,
    REQUEST_CLEAR,
    REQUEST_LINK_STATE,
    REQUEST_POWER,
    REQUEST_PORT_ERROR,
    REQUEST_PORT_EVENT,
    // The status and the clear of a change of the hub itself.
    REQUEST_HUB_STATUS,
    REQUEST_HUB_CLEAR,
    // Any sleep but the 10 ms between the status reads of a reset. The value
    // is the time in milliseconds.
    REQUEST_SLEEP
};

#define REQUESTS_MAX 256

static struct {
    uint16_t            Status;
    uint16_t            Change;
    struct ResetOutcome Hot;
    struct ResetOutcome Warm;
    // The reset that is under way, and the status reads it still takes.
    const struct ResetOutcome* Running;
    int                 PollsLeft;

    enum Request        Requests[REQUESTS_MAX];
    uint16_t            Values[REQUESTS_MAX];
    int                 RequestCount;
    int                 StatusReads;
    int                 Sleeps;
    // Makes the request with this number (counted from 1) fail. 0 for none.
    int                 FailRequest;
    int                 Total;
    // The index a link state request carried.
    uint16_t            LinkStateIndex;
    uint8_t             LastPort;
    // The hub does not take the clear of a port's enable.
    bool                KeepEnabled;
    // Number of ports the hub descriptor names.
    uint8_t             DescriptorPorts;
    // The status of the port once it was powered on. 0 leaves it as it is.
    uint16_t            PoweredStatus;
    // The status and change words of the hub itself.
    uint16_t            HubStatus;
    uint16_t            HubChange;
    // The over-current of the hub does not end when its ports are powered on.
    bool                KeepHubOverCurrent;
} g_port;

static bool
__Record(
    _In_ enum Request request,
    _In_ uint16_t     value)
{
    CHECK(g_port.RequestCount < REQUESTS_MAX);
    g_port.Requests[g_port.RequestCount] = request;
    g_port.Values[g_port.RequestCount++] = value;
    g_port.Total++;
    return g_port.FailRequest != 0 && g_port.Total == g_port.FailRequest;
}

static int
__TestSleep(
    _In_  const struct timespec* duration,
    _Out_ struct timespec*       remaining)
{
    (void)remaining;
    CHECK(duration->tv_sec == 0 && duration->tv_nsec % NSEC_PER_MSEC == 0 && duration->tv_nsec < NSEC_PER_SEC);
    if (duration->tv_nsec == 10 * NSEC_PER_MSEC) {
        g_port.Sleeps++;
    } else {
        (void)__Record(REQUEST_SLEEP, (uint16_t)(duration->tv_nsec / NSEC_PER_MSEC));
    }
    return 0;
}

// GET_STATUS and CLEAR_FEATURE of the hub itself.
static enum USBTransferCode
__HubRequest(
    _In_ uint8_t  type,
    _In_ uint8_t  feature,
    _In_ uint16_t index,
    _In_ uint16_t length,
    _In_ void*    buffer)
{
    HubStatus_t* status = buffer;

    CHECK(index == 0);
    if (type == USBPACKET_TYPE_GET_STATUS) {
        CHECK(length == 4);
        if (__Record(REQUEST_HUB_STATUS, 0)) {
            return USBTRANSFERCODE_STALL;
        }
        status->Status = g_port.HubStatus;
        status->Change = g_port.HubChange;
        return USBTRANSFERCODE_SUCCESS;
    }

    CHECK(type == USBPACKET_TYPE_CLR_FEATURE && length == 0);
    if (__Record(REQUEST_HUB_CLEAR, feature)) {
        return USBTRANSFERCODE_STALL;
    }
    switch (feature) {
        case HUB_FEATURE_C_HUB_LOCAL_POWER:  g_port.HubChange &= (uint16_t)~HUB_CHANGE_LOCAL_POWER; break;
        case HUB_FEATURE_C_HUB_OVER_CURRENT: g_port.HubChange &= (uint16_t)~HUB_CHANGE_OVERCURRENT; break;
        default: CHECK(false);
    }
    return USBTRANSFERCODE_SUCCESS;
}

// GET_STATUS and CLEAR_FEATURE of a port, which the driver sends as raw
// requests.
enum USBTransferCode
UsbExecutePacket(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    PortStatus_t* status = buffer;

    // The hub descriptor, of the type that fits the speed of the hub. Its
    // third byte is the number of ports in both layouts.
    if (type == USBPACKET_TYPE_GET_DESC) {
        CHECK(length == 8 && valueHigh == (context->speed >= USBSPEED_SUPER ?
              DESCRIPTOR_TYPE_HUB_SUPERSPEED : DESCRIPTOR_TYPE_HUB));
        memset(buffer, 0, length);
        ((uint8_t*)buffer)[2] = g_port.DescriptorPorts;
        return USBTRANSFERCODE_SUCCESS;
    }

    if (!(direction & USBPACKET_DIRECTION_OTHER)) {
        CHECK((direction & USBPACKET_DIRECTION_CLASS) && valueHigh == 0);
        return __HubRequest(type, valueLow, index, length, buffer);
    }

    g_port.LastPort = (uint8_t)index;
    if (type == USBPACKET_TYPE_GET_STATUS) {
        CHECK(length == 4 && (direction & USBPACKET_DIRECTION_IN));
        if (__Record(REQUEST_GET_STATUS, 0)) {
            return USBTRANSFERCODE_STALL;
        }
        g_port.StatusReads++;
        // A reset ends between two status reads.
        if (g_port.Running != NULL && g_port.PollsLeft >= 0 && g_port.PollsLeft-- == 0) {
            g_port.Status = g_port.Running->Status;
            g_port.Change |= g_port.Running->Change;
            g_port.Running = NULL;
        }
        status->Status = g_port.Status;
        status->Change = g_port.Change;
        return USBTRANSFERCODE_SUCCESS;
    }

    CHECK(type == USBPACKET_TYPE_CLR_FEATURE && length == 0 && valueHigh == 0);
    if (__Record(REQUEST_CLEAR, valueLow)) {
        return USBTRANSFERCODE_STALL;
    }
    switch (valueLow) {
        case HUB_FEATURE_PORT_ENABLE:
            if (!g_port.KeepEnabled) {
                g_port.Status &= (uint16_t)~HUB_PORT_STATUS_ENABLED;
            }
            break;
        case HUB_FEATURE_C_PORT_CONNECTION:   g_port.Change &= (uint16_t)~HUB_PORT_CHANGE_CONNECTED; break;
        case HUB_FEATURE_C_PORT_ENABLE:       g_port.Change &= (uint16_t)~HUB_PORT_CHANGE_DISABLE; break;
        case HUB_FEATURE_C_PORT_SUSPEND:      g_port.Change &= (uint16_t)~HUB_PORT_CHANGE_SUSPEND; break;
        case HUB_FEATURE_C_PORT_OVER_CURRENT: g_port.Change &= (uint16_t)~HUB_PORT_CHANGE_OVERCURRENT; break;
        case HUB_FEATURE_C_PORT_RESET:        g_port.Change &= (uint16_t)~HUB_PORT_CHANGE_RESET; break;
        case HUB_FEATURE_C_BH_PORT_RESET:     g_port.Change &= (uint16_t)~HUB_SS_PORT_CHANGE_BH_RESET; break;
        case HUB_FEATURE_C_PORT_LINK_STATE:   g_port.Change &= (uint16_t)~HUB_SS_PORT_CHANGE_LINK_STATE; break;
        case HUB_FEATURE_C_PORT_CONFIG_ERROR: g_port.Change &= (uint16_t)~HUB_SS_PORT_CHANGE_CONFIG_ERROR; break;
        default: CHECK(false);
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbSetFeature(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               target,
    _In_ uint16_t              index,
    _In_ uint16_t              feature)
{
    (void)context;
    CHECK(target == (USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_OTHER));
    g_port.LastPort = (uint8_t)(index & 0xFF);
    switch (feature) {
        case HUB_FEATURE_PORT_RESET:
        case HUB_FEATURE_BH_PORT_RESET:
            // A warm reset may be asked for while a hot reset still shows.
            CHECK(index == g_port.LastPort);
            CHECK(g_port.Running == NULL || feature == HUB_FEATURE_BH_PORT_RESET);
            if (__Record(feature == HUB_FEATURE_PORT_RESET ? REQUEST_HOT_RESET : REQUEST_WARM_RESET, 0)) {
                return USBTRANSFERCODE_STALL;
            }
            g_port.Running = feature == HUB_FEATURE_PORT_RESET ? &g_port.Hot : &g_port.Warm;
            g_port.PollsLeft = g_port.Running->Polls;
            g_port.Status |= HUB_PORT_STATUS_RESET;
            return USBTRANSFERCODE_SUCCESS;
        case HUB_FEATURE_PORT_LINK_STATE:
            if (__Record(REQUEST_LINK_STATE, index)) {
                return USBTRANSFERCODE_STALL;
            }
            g_port.LinkStateIndex = index;
            return USBTRANSFERCODE_SUCCESS;
        case HUB_FEATURE_PORT_POWER:
            (void)__Record(REQUEST_POWER, g_port.LastPort);
            if (g_port.PoweredStatus != 0) {
                g_port.Status = g_port.PoweredStatus;
            }
            if (!g_port.KeepHubOverCurrent) {
                g_port.HubStatus &= (uint16_t)~HUB_STATUS_OVERCURRENT_ACTIVE;
            }
            return USBTRANSFERCODE_SUCCESS;
        default:
            CHECK(false);
    }
    return USBTRANSFERCODE_INVALID;
}

oserr_t
UsbPortError(
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    CHECK(deviceId == TEST_HUB_ID);
    (void)__Record(REQUEST_PORT_ERROR, portAddress);
    return OS_EOK;
}

oserr_t
UsbEventPort(
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    CHECK(deviceId == TEST_HUB_ID);
    (void)__Record(REQUEST_PORT_EVENT, portAddress);
    return OS_EOK;
}

// The end of a hub: the transfer that is taken back, and the buffer it used.
static uint8_t       g_statusBuffer[0x100];
static oserr_t       g_dequeueResult;
static int           g_dequeues;
static int           g_freedBuffers;
static int           g_eventsStopped;
static int           g_unregistered;

oserr_t
UsbTransferDequeuePeriodic(
    _In_ usb_device_context_t* context,
    _In_ uuid_t                transferId)
{
    (void)context;
    CHECK(transferId == 23 && g_eventsStopped == 1 && g_freedBuffers == 0);
    g_dequeues++;
    return g_dequeueResult;
}

BufferPool_t* UsbRetrievePool(void) { return (BufferPool_t*)&g_statusBuffer[0]; }
oserr_t UsbHubUnregister(uuid_t deviceId) { CHECK(deviceId == TEST_HUB_ID); g_unregistered++; return OS_EOK; }
gracht_client_t* GetGrachtClient(void) { return NULL; }
int ctt_usbhost_unsubscribe(gracht_client_t* client, struct gracht_message_context* context) { return 0; }

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    CHECK(pool == UsbRetrievePool() && address == &g_statusBuffer[0]);
    g_freedBuffers++;
    return OS_EOK;
}

// The event job of the driver (events.c) is not part of this test. The
// handlers of main.c that would start it are not called. The end of a hub
// stops it.
void HubEventsQueue(HubDevice_t* hubDevice, enum USBTransferCode transferStatus, size_t dataIndex) { CHECK(false); }
void HubEventsStart(HubDevice_t* hubDevice) { CHECK(false); }
void HubEventsStop(HubDevice_t* hubDevice) { g_eventsStopped++; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex) { CHECK(false); }
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; }

// The answers of the usbhub contract the handlers of main.c send.
static oserr_t             g_answerStatus;
static USBPortDescriptor_t g_answerPort;

int
ctt_usbhub_query_port_response(
    struct gracht_message* message,
    oserr_t                status,
    uint8_t*               descriptor,
    uint32_t               descriptor_count)
{
    (void)message;
    CHECK(descriptor_count == sizeof(g_answerPort));
    g_answerStatus = status;
    memcpy(&g_answerPort, descriptor, sizeof(g_answerPort));
    return 0;
}

int
ctt_usbhub_reset_port_response(
    struct gracht_message* message,
    oserr_t                status,
    uint8_t*               descriptor,
    uint32_t               descriptor_count)
{
    return ctt_usbhub_query_port_response(message, status, descriptor, descriptor_count);
}

int
ctt_usbhub_disable_port_response(
    struct gracht_message* message,
    oserr_t                status)
{
    (void)message;
    g_answerStatus = status;
    return 0;
}

// ---------------------------------------------------------------------------
// The fixture: one hub of a kind with the model as each of its ports.
// ---------------------------------------------------------------------------
static UsbDevice_t g_usbDevice;
static HubDevice_t g_hub;

static void
__Setup(
    _In_ enum HubKind kind,
    _In_ uint16_t     status)
{
    memset(&g_port, 0, sizeof(g_port));
    memset(&g_usbDevice, 0, sizeof(g_usbDevice));
    memset(&g_hub, 0, sizeof(g_hub));
    g_logText[0] = '\0';
    g_warnings = 0;
    g_errors = 0;
    g_usbDevice.Base.Id = TEST_HUB_ID;
    g_usbDevice.DeviceContext.speed = kind == HUB_KIND_SUPERSPEED ? USBSPEED_SUPER : USBSPEED_HIGH;
    g_hub.Base = &g_usbDevice;
    g_hub.Kind = kind;
    g_hub.PortCount = TEST_PORTS;
    g_port.Status = status;
}

static int
__Count(
    _In_ enum Request request)
{
    int count = 0;

    for (int i = 0; i < g_port.RequestCount; i++) {
        count += g_port.Requests[i] == request ? 1 : 0;
    }
    return count;
}

// Whether the given feature was cleared exactly once.
static bool
__ClearedOnce(
    _In_ uint8_t feature)
{
    int count = 0;

    for (int i = 0; i < g_port.RequestCount; i++) {
        count += g_port.Requests[i] == REQUEST_CLEAR && g_port.Values[i] == feature ? 1 : 0;
    }
    return count == 1;
}

// The position of the first request of a kind, or -1.
static int
__First(
    _In_ enum Request request)
{
    for (int i = 0; i < g_port.RequestCount; i++) {
        if (g_port.Requests[i] == request) {
            return i;
        }
    }
    return -1;
}

static void
__TestPortState(void)
{
    struct HubPortState state;
    uint8_t             features[HUB_PORT_CHANGE_FEATURES_MAX];
    unsigned int        link;

    // A USB 2 port: bit 8 is power, bit 9 low speed, bit 10 high speed.
    HubPortStateDecode(HUB_KIND_USB2, 0x0000, &state);
    CHECK(!state.Connected && !state.Enabled && !state.Powered && !state.Resetting && !state.OverCurrent);
    CHECK(state.Speed == USBSPEED_FULL && state.Link == HUB_LINK_U0);
    HubPortStateDecode(HUB_KIND_USB2, 0x0103, &state);
    CHECK(state.Connected && state.Enabled && state.Powered && state.Speed == USBSPEED_FULL);
    HubPortStateDecode(HUB_KIND_USB2, 0x0303, &state);
    CHECK(state.Powered && state.Speed == USBSPEED_LOW);
    HubPortStateDecode(HUB_KIND_USB2, 0x0503, &state);
    CHECK(state.Powered && state.Speed == USBSPEED_HIGH);
    HubPortStateDecode(HUB_KIND_USB2, 0x0200, &state);
    CHECK(!state.Powered && state.Speed == USBSPEED_LOW);
    HubPortStateDecode(HUB_KIND_USB2, 0x0018, &state);
    CHECK(state.Resetting && state.OverCurrent && !state.Connected);
    // Bits 5 to 8 are no link state on a USB 2 hub.
    HubPortStateDecode(HUB_KIND_USB2, 0x01c1, &state);
    CHECK(state.Link == HUB_LINK_U0 && state.Powered && state.Connected);
    CHECK(!HubPortNeedsWarmReset(HUB_KIND_USB2, &state));

    // A SuperSpeed port: bit 9 is power and says nothing about the speed.
    // Its device is a SuperSpeed device whatever the other bits are.
    HubPortStateDecode(HUB_KIND_SUPERSPEED, 0x0203, &state);
    CHECK(state.Connected && state.Enabled && state.Powered && state.Speed == USBSPEED_SUPER);
    CHECK(state.Link == HUB_LINK_U0);
    HubPortStateDecode(HUB_KIND_SUPERSPEED, 0x0003, &state);
    CHECK(!state.Powered && state.Speed == USBSPEED_SUPER);
    HubPortStateDecode(HUB_KIND_SUPERSPEED, 0x0100, &state);
    CHECK(!state.Powered && state.Link == HUB_LINK_RECOVERY);
    HubPortStateDecode(HUB_KIND_SUPERSPEED, 0x0603, &state);
    CHECK(state.Powered && state.Speed == USBSPEED_SUPER);
    HubPortStateDecode(HUB_KIND_SUPERSPEED, 0x0218, &state);
    CHECK(state.Resetting && state.OverCurrent && state.Powered && !state.Connected);

    // Every link state is read from bits 5 to 8. Only SS.Inactive and
    // Compliance Mode ask for a warm reset.
    for (link = 0; link <= HUB_LINK_LOOPBACK; link++) {
        HubPortStateDecode(HUB_KIND_SUPERSPEED, (uint16_t)(0x0201 | (link << 5)), &state);
        CHECK(state.Link == (enum HubLinkState)link && state.Connected && state.Powered);
        CHECK(HubPortNeedsWarmReset(HUB_KIND_SUPERSPEED, &state) ==
              (link == HUB_LINK_SS_INACTIVE || link == HUB_LINK_COMPLIANCE));
        // The same link state on a USB 2 hub means nothing.
        CHECK(!HubPortNeedsWarmReset(HUB_KIND_USB2, &state));
    }

    // The change bits that only have to be cleared. Connection (bit 0) and
    // over-current (bit 3) have handlers of their own and are left out.
    CHECK(HubPortChangesToClear(HUB_KIND_USB2, 0x0000, features) == 0);
    CHECK(HubPortChangesToClear(HUB_KIND_USB2, 0x0009, features) == 0);
    CHECK(HubPortChangesToClear(HUB_KIND_USB2, 0x0016, features) == 3);
    CHECK(features[0] == HUB_FEATURE_C_PORT_RESET && features[1] == HUB_FEATURE_C_PORT_ENABLE);
    CHECK(features[2] == HUB_FEATURE_C_PORT_SUSPEND);
    // Bits 5 to 7 are not used on a USB 2 hub.
    CHECK(HubPortChangesToClear(HUB_KIND_USB2, 0x00e0, features) == 0);
    CHECK(HubPortChangesToClear(HUB_KIND_SUPERSPEED, 0x0009, features) == 0);
    CHECK(HubPortChangesToClear(HUB_KIND_SUPERSPEED, 0x00f0, features) == 4);
    CHECK(features[0] == HUB_FEATURE_C_PORT_RESET && features[1] == HUB_FEATURE_C_BH_PORT_RESET);
    CHECK(features[2] == HUB_FEATURE_C_PORT_LINK_STATE && features[3] == HUB_FEATURE_C_PORT_CONFIG_ERROR);
    // Bits 1 and 2 are not used on a SuperSpeed hub.
    CHECK(HubPortChangesToClear(HUB_KIND_SUPERSPEED, 0x0006, features) == 0);
    CHECK(HubPortChangesToClear(HUB_KIND_SUPERSPEED, 0x0040, features) == 1);
    CHECK(features[0] == HUB_FEATURE_C_PORT_LINK_STATE);
    puts("USB hub ports: status and change words of USB 2 and SuperSpeed hubs, link states and the warm reset rule passed");
}

static void
__TestKind(void)
{
    static const enum USBSpeed speeds[] = {
        USBSPEED_LOW, USBSPEED_FULL, USBSPEED_HIGH, USBSPEED_SUPER, USBSPEED_SUPER_PLUS
    };
    UsbDevice_t* device;
    HubDevice_t* hub;
    unsigned int i;

    // The kind of a hub is the speed it was enumerated at.
    for (i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        device = calloc(1, sizeof(UsbDevice_t));
        CHECK(device != NULL);
        device->DeviceContext.speed = (uint8_t)speeds[i];
        hub = HubDeviceCreate(device);
        CHECK(hub != NULL);
        CHECK(hub->Kind == (speeds[i] >= USBSPEED_SUPER ? HUB_KIND_SUPERSPEED : HUB_KIND_USB2));
        free(hub);
        free(device);
    }

    // A route string names a port with four bits. A SuperSpeed hub with
    // more than 15 ports is refused with one error line. A USB 2 hub has no
    // such limit.
    __Setup(HUB_KIND_SUPERSPEED, 0);
    g_port.DescriptorPorts = 15;
    CHECK(__GetHubDescriptor(&g_hub) == OS_EOK && g_hub.PortCount == 15 && g_errors == 0);
    g_port.DescriptorPorts = 16;
    CHECK(__GetHubDescriptor(&g_hub) == OS_ENOTSUPPORTED && g_errors == 1 && g_hub.PortCount == 15);
    __Setup(HUB_KIND_USB2, 0);
    g_port.DescriptorPorts = 16;
    CHECK(__GetHubDescriptor(&g_hub) == OS_EOK && g_hub.PortCount == 16 && g_errors == 0);
    puts("USB hub ports: a hub at SuperSpeed or above is a SuperSpeed hub, with at most 15 ports passed");
}

static void
__TestResetUsb2(void)
{
    // A reset that works: the reset bit clears after three status reads, the
    // port is enabled and its reset change is cleared once.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Hot = (struct ResetOutcome) { 3, 0x0503, HUB_PORT_CHANGE_RESET };
    CHECK(HubResetPort(&g_hub, 2) == OS_EOK && g_port.LastPort == 2);
    CHECK(__Count(REQUEST_HOT_RESET) == 1 && __Count(REQUEST_WARM_RESET) == 0);
    CHECK(g_port.Requests[0] == REQUEST_HOT_RESET && g_port.StatusReads == 4 && g_port.Sleeps == 3);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_RESET) && __Count(REQUEST_CLEAR) == 1 && g_port.Change == 0);

    // A reset without a change bit clears nothing.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Hot = (struct ResetOutcome) { 0, 0x0103, 0 };
    CHECK(HubResetPort(&g_hub, 1) == OS_EOK && __Count(REQUEST_CLEAR) == 0 && g_port.StatusReads == 1);

    // The port is empty after the reset: the device was pulled meanwhile.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Hot = (struct ResetOutcome) { 1, 0x0100, HUB_PORT_CHANGE_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_ENOENT && __Count(REQUEST_HOT_RESET) == 1);
    CHECK(__Count(REQUEST_WARM_RESET) == 0 && __ClearedOnce(HUB_FEATURE_C_PORT_RESET));

    // The reset never ends: 50 status reads 10 ms apart, then a timeout. A
    // USB 2 hub has no warm reset to try.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Hot = (struct ResetOutcome) { -1, 0, 0 };
    CHECK(HubResetPort(&g_hub, 1) == OS_ETIMEOUT && g_port.StatusReads == 50 && g_port.Sleeps == 50);
    CHECK(__Count(REQUEST_HOT_RESET) == 1 && __Count(REQUEST_WARM_RESET) == 0 && g_warnings == 0);

    // A request that fails: the reset itself, a status read, a clear.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.FailRequest = 1;
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT && g_port.StatusReads == 0);
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Hot = (struct ResetOutcome) { 3, 0x0103, HUB_PORT_CHANGE_RESET };
    g_port.FailRequest = 3;
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT && g_port.StatusReads == 1);
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Hot = (struct ResetOutcome) { 0, 0x0103, HUB_PORT_CHANGE_RESET };
    g_port.FailRequest = 3;
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT && __Count(REQUEST_CLEAR) == 1);
    puts("USB hub ports: reset of a USB 2 port, an empty port, a reset that never ends and failing requests passed");
}

static void
__TestResetSuperSpeed(void)
{
    // A sound link: the status is read first, then a hot reset runs. The
    // reset change and the link state change it left are cleared.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) { 2, SS_STATUS_ACTIVE, HUB_PORT_CHANGE_RESET | HUB_SS_PORT_CHANGE_LINK_STATE };
    CHECK(HubResetPort(&g_hub, 3) == OS_EOK && g_port.LastPort == 3);
    CHECK(g_port.Requests[0] == REQUEST_GET_STATUS && g_port.Requests[1] == REQUEST_HOT_RESET);
    CHECK(__Count(REQUEST_HOT_RESET) == 1 && __Count(REQUEST_WARM_RESET) == 0);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_RESET) && __ClearedOnce(HUB_FEATURE_C_PORT_LINK_STATE));
    CHECK(__Count(REQUEST_CLEAR) == 2 && g_port.Change == 0 && g_warnings == 0);

    // A link in SS.Inactive, and one in Compliance Mode: a hot reset would
    // do nothing, so the warm reset comes first and no hot reset is sent.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_INACTIVE);
    g_port.Warm = (struct ResetOutcome) {
        4, SS_STATUS_ACTIVE, HUB_PORT_CHANGE_RESET | HUB_SS_PORT_CHANGE_BH_RESET | HUB_SS_PORT_CHANGE_LINK_STATE
    };
    CHECK(HubResetPort(&g_hub, 1) == OS_EOK);
    CHECK(__Count(REQUEST_HOT_RESET) == 0 && __Count(REQUEST_WARM_RESET) == 1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_RESET) && __ClearedOnce(HUB_FEATURE_C_BH_PORT_RESET));
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_LINK_STATE) && g_port.Change == 0 && g_warnings == 0);
    __Setup(HUB_KIND_SUPERSPEED, HUB_SS_PORT_STATUS_POWER | SS_STATUS_LINK(HUB_LINK_COMPLIANCE));
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_ACTIVE, HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_EOK && __Count(REQUEST_HOT_RESET) == 0 && __Count(REQUEST_WARM_RESET) == 1);

    // A hot reset that leaves the port disabled is followed by one warm
    // reset, with one warning line.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) {
        1, HUB_PORT_STATUS_CONNECTED | HUB_SS_PORT_STATUS_POWER | SS_STATUS_LINK(HUB_LINK_POLLING), HUB_PORT_CHANGE_RESET
    };
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_ACTIVE, HUB_PORT_CHANGE_RESET | HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_EOK);
    CHECK(__Count(REQUEST_HOT_RESET) == 1 && __Count(REQUEST_WARM_RESET) == 1 && g_warnings == 1);
    CHECK(__First(REQUEST_HOT_RESET) < __First(REQUEST_WARM_RESET) && g_port.Change == 0);

    // A hot reset that leaves the link in SS.Inactive, and one that never
    // ends: the same.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) { 1, SS_STATUS_INACTIVE | HUB_PORT_STATUS_ENABLED, HUB_PORT_CHANGE_RESET };
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_ACTIVE, HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_EOK && __Count(REQUEST_WARM_RESET) == 1);
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) { -1, 0, 0 };
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_ACTIVE, HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_EOK && __Count(REQUEST_HOT_RESET) == 1 && __Count(REQUEST_WARM_RESET) == 1);
    CHECK(g_port.StatusReads == 1 + 50 + 2 && g_warnings == 1 && g_port.Change == 0);

    // The warm reset does not help either: an error, and no third reset.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) { 1, SS_STATUS_INACTIVE, HUB_PORT_CHANGE_RESET };
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_INACTIVE, HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT);
    CHECK(__Count(REQUEST_HOT_RESET) == 1 && __Count(REQUEST_WARM_RESET) == 1);
    // A warm reset that came first and failed is not repeated.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_INACTIVE);
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_INACTIVE, HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT && __Count(REQUEST_WARM_RESET) == 1);
    CHECK(__Count(REQUEST_HOT_RESET) == 0);
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_INACTIVE);
    g_port.Warm = (struct ResetOutcome) { -1, 0, 0 };
    CHECK(HubResetPort(&g_hub, 1) == OS_ETIMEOUT && __Count(REQUEST_WARM_RESET) == 1 && g_port.StatusReads == 51);

    // The port is empty after the hot reset. An empty port gets no warm
    // reset.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) { 1, SS_STATUS_EMPTY, HUB_PORT_CHANGE_RESET | HUB_SS_PORT_CHANGE_LINK_STATE };
    CHECK(HubResetPort(&g_hub, 1) == OS_ENOENT && __Count(REQUEST_WARM_RESET) == 0 && g_warnings == 0);
    CHECK(g_port.Change == 0);
    // Empty after the warm reset that followed a failed hot reset.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Hot = (struct ResetOutcome) { 1, SS_STATUS_INACTIVE, 0 };
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_EMPTY, HUB_SS_PORT_CHANGE_BH_RESET };
    CHECK(HubResetPort(&g_hub, 1) == OS_ENOENT && __Count(REQUEST_WARM_RESET) == 1);

    // The first status read fails.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.FailRequest = 1;
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT && __Count(REQUEST_HOT_RESET) == 0);
    // The reset request fails: no warm reset is tried on a hub that does
    // not answer.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.FailRequest = 2;
    CHECK(HubResetPort(&g_hub, 1) == OS_EDEVFAULT && __Count(REQUEST_WARM_RESET) == 0);
    puts("USB hub ports: reset of a SuperSpeed port, warm reset first for a failed link, one warm reset after a "
         "failed hot reset, no warm reset for an empty port passed");
}

// Hands a status change of one port to the driver's event code.
static void
__Interrupt(
    _In_ uint8_t port)
{
    uint8_t changeMap[32] = { 0 };

    changeMap[port / 8] = (uint8_t)(1U << (port % 8));
    g_port.RequestCount = 0;
    g_port.StatusReads = 0;
    HubInterrupt(&g_hub, changeMap);
}

static void
__TestChanges(void)
{
    // A link state change of a sound link: cleared once, and nothing is
    // told to the USB stack.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Change = HUB_SS_PORT_CHANGE_LINK_STATE;
    __Interrupt(2);
    CHECK(g_port.LastPort == 2 && g_port.StatusReads == 1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_LINK_STATE) && __Count(REQUEST_CLEAR) == 1 && g_port.Change == 0);
    CHECK(__Count(REQUEST_PORT_ERROR) == 0 && __Count(REQUEST_PORT_EVENT) == 0 && g_warnings == 0);

    // A finished warm reset and a reset change.
    g_port.Change = HUB_SS_PORT_CHANGE_BH_RESET | HUB_PORT_CHANGE_RESET;
    __Interrupt(2);
    CHECK(__ClearedOnce(HUB_FEATURE_C_BH_PORT_RESET) && __ClearedOnce(HUB_FEATURE_C_PORT_RESET));
    CHECK(__Count(REQUEST_CLEAR) == 2 && g_port.Change == 0);

    // A link that could not be set up: cleared, and logged once per port.
    g_port.Change = HUB_SS_PORT_CHANGE_CONFIG_ERROR;
    __Interrupt(2);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_CONFIG_ERROR) && g_warnings == 1);
    g_port.Change = HUB_SS_PORT_CHANGE_CONFIG_ERROR;
    __Interrupt(2);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_CONFIG_ERROR) && g_warnings == 1);
    g_port.Change = HUB_SS_PORT_CHANGE_CONFIG_ERROR;
    __Interrupt(3);
    CHECK(g_warnings == 2 && g_port.Change == 0);

    // A hub that keeps a change bit set whatever is cleared: the driver
    // handles the port once per report and returns.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Change = 0x8000 | HUB_SS_PORT_CHANGE_LINK_STATE;
    __Interrupt(1);
    CHECK(g_port.StatusReads == 1 && __Count(REQUEST_CLEAR) == 1);

    // The link of a port in use fails. The USB stack is told that the
    // device is gone, the port gets a warm reset, and the device that is
    // there afterwards is reported as a new one, in that order.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_INACTIVE);
    g_port.Change = HUB_SS_PORT_CHANGE_LINK_STATE;
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_ACTIVE, HUB_SS_PORT_CHANGE_BH_RESET | HUB_PORT_CHANGE_RESET };
    __Interrupt(4);
    CHECK(__Count(REQUEST_PORT_ERROR) == 1 && __Count(REQUEST_WARM_RESET) == 1 && __Count(REQUEST_PORT_EVENT) == 1);
    CHECK(__Count(REQUEST_HOT_RESET) == 0 && g_port.Values[__First(REQUEST_PORT_ERROR)] == 4);
    CHECK(__First(REQUEST_PORT_ERROR) < __First(REQUEST_WARM_RESET));
    CHECK(__First(REQUEST_WARM_RESET) < __First(REQUEST_PORT_EVENT) && g_port.Change == 0);
    CHECK(g_warnings == 1 && g_errors == 0);

    // The port is empty after the warm reset: no new device is reported.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_INACTIVE);
    g_port.Change = HUB_SS_PORT_CHANGE_LINK_STATE;
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_EMPTY, HUB_SS_PORT_CHANGE_BH_RESET };
    __Interrupt(1);
    CHECK(__Count(REQUEST_PORT_ERROR) == 1 && __Count(REQUEST_WARM_RESET) == 1 && __Count(REQUEST_PORT_EVENT) == 0);
    CHECK(g_errors == 0);

    // The warm reset fails: one error line, and no new device.
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_INACTIVE);
    g_port.Change = HUB_SS_PORT_CHANGE_LINK_STATE;
    g_port.Warm = (struct ResetOutcome) { 1, SS_STATUS_INACTIVE, HUB_SS_PORT_CHANGE_BH_RESET };
    __Interrupt(1);
    CHECK(__Count(REQUEST_PORT_ERROR) == 1 && __Count(REQUEST_PORT_EVENT) == 0 && g_errors == 1);

    // A USB 2 hub: a port that was disabled after an error, a finished
    // resume and a reset change are each cleared once. Bits 5 to 7 mean
    // nothing there, and bit 6 does not start a link recovery.
    __Setup(HUB_KIND_USB2, 0x01c3);
    g_port.Change = HUB_PORT_CHANGE_DISABLE | HUB_PORT_CHANGE_SUSPEND | HUB_PORT_CHANGE_RESET | 0x00e0;
    __Interrupt(1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_ENABLE) && __ClearedOnce(HUB_FEATURE_C_PORT_SUSPEND));
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_RESET) && __Count(REQUEST_CLEAR) == 3);
    CHECK(__Count(REQUEST_PORT_ERROR) == 0 && __Count(REQUEST_WARM_RESET) == 0 && g_warnings == 0);

    // A connection change is cleared and reported, on both kinds of hub.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Change = HUB_PORT_CHANGE_CONNECTED;
    __Interrupt(1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_CONNECTION) && __Count(REQUEST_PORT_EVENT) == 1);
    __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
    g_port.Change = HUB_PORT_CHANGE_CONNECTED | HUB_SS_PORT_CHANGE_LINK_STATE;
    __Interrupt(1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_CONNECTION) && __ClearedOnce(HUB_FEATURE_C_PORT_LINK_STATE));
    CHECK(__Count(REQUEST_PORT_EVENT) == 1 && __Count(REQUEST_PORT_ERROR) == 0);
    puts("USB hub ports: SuperSpeed change bits cleared once, a config error logged once per port, a failed link "
         "removed, warm reset and reported again passed");
}

// Hands a change of the hub itself to the driver's event code.
static void
__HubInterrupt(void)
{
    uint8_t changeMap[32] = { 1 };

    g_port.RequestCount = 0;
    g_port.StatusReads = 0;
    HubInterrupt(&g_hub, changeMap);
}

// Whether the requests from `first` on are exactly the given ones, and the last
// ones the driver made.
static bool
__EndsWith(
    _In_ int                 first,
    _In_ const enum Request* requests,
    _In_ int                 count)
{
    if (first < 0 || g_port.RequestCount != first + count) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (g_port.Requests[first + i] != requests[i]) {
            return false;
        }
    }
    return true;
}

#define OC_MODE_PORT (HUB_CHARACTERISTICS_OCMODE_INDIVIDUAL << 3)
#define OC_MODE_NONE (2 << 3)

static void
__TestPortOverCurrent(void)
{
    // The whole of the handling, after the status read of the event: the USB
    // stack hears that the device is gone, the change is cleared, the port
    // cools down, gets power, waits for the power, is scanned and reported, and
    // its status is read once more.
    static const enum Request recovered[] = {
        REQUEST_GET_STATUS, REQUEST_PORT_ERROR, REQUEST_CLEAR, REQUEST_SLEEP, REQUEST_POWER, REQUEST_SLEEP,
        REQUEST_GET_STATUS, REQUEST_PORT_EVENT, REQUEST_GET_STATUS
    };
    // The same for a port that still has its over-current and is empty.
    static const enum Request stuck[] = {
        REQUEST_GET_STATUS, REQUEST_PORT_ERROR, REQUEST_CLEAR, REQUEST_SLEEP, REQUEST_POWER, REQUEST_SLEEP,
        REQUEST_GET_STATUS, REQUEST_GET_STATUS
    };
    static const enum HubKind kinds[] = { HUB_KIND_USB2, HUB_KIND_SUPERSPEED };

    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        __Setup(kinds[i], HUB_PORT_STATUS_OVERCURRENT);
        g_hub.HubCharacteristics = OC_MODE_PORT;
        g_hub.PowerOnDelay = 50;
        g_port.Change = HUB_PORT_CHANGE_OVERCURRENT;
        // Connected, enabled and powered. The enable bit is bit 1, which means
        // over-current in the status word of the hub itself.
        g_port.PoweredStatus = kinds[i] == HUB_KIND_SUPERSPEED ? SS_STATUS_ACTIVE : 0x0103;
        __Interrupt(3);
        CHECK(__EndsWith(0, recovered, sizeof(recovered) / sizeof(recovered[0])));
        CHECK(g_port.LastPort == 3 && g_port.Values[1] == 3 && g_port.Values[4] == 3 && g_port.Values[7] == 3);
        CHECK(g_port.Values[3] == 100 && g_port.Values[5] == 50);
        CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_OVER_CURRENT) && g_port.Change == 0 && g_errors == 0);

        // The over-current does not end. The handler returns all the same,
        // and logs it once.
        __Setup(kinds[i], HUB_PORT_STATUS_OVERCURRENT);
        g_hub.HubCharacteristics = OC_MODE_PORT;
        g_hub.PowerOnDelay = 50;
        g_port.Change = HUB_PORT_CHANGE_OVERCURRENT;
        __Interrupt(2);
        CHECK(__EndsWith(0, stuck, sizeof(stuck) / sizeof(stuck[0])));
        CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_OVER_CURRENT) && g_port.Change == 0);
        CHECK(g_errors == 1 && strstr(g_logText, "USB hub 30: the over-current of port 2 has not ended") != NULL);
    }

    // Other changes in the same report are each cleared once as well.
    __Setup(HUB_KIND_USB2, HUB_PORT_STATUS_OVERCURRENT);
    g_hub.HubCharacteristics = OC_MODE_PORT;
    g_hub.PowerOnDelay = 50;
    g_port.Change = HUB_PORT_CHANGE_OVERCURRENT | HUB_PORT_CHANGE_DISABLE;
    __Interrupt(1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_OVER_CURRENT) && __ClearedOnce(HUB_FEATURE_C_PORT_ENABLE));
    CHECK(__Count(REQUEST_CLEAR) == 2 && g_port.Change == 0);

    // The clear fails: it is logged and not repeated, and the port still gets
    // its power back.
    __Setup(HUB_KIND_USB2, HUB_PORT_STATUS_OVERCURRENT);
    g_hub.HubCharacteristics = OC_MODE_PORT;
    g_hub.PowerOnDelay = 50;
    g_port.Change = HUB_PORT_CHANGE_OVERCURRENT;
    g_port.PoweredStatus = 0x0100;
    g_port.FailRequest = 3;
    __Interrupt(1);
    CHECK(__Count(REQUEST_CLEAR) == 1 && __Count(REQUEST_POWER) == 1 && g_errors == 1);
    CHECK(strstr(g_logText, "clearing the over-current change of port 1 failed") != NULL);

    // The last status read fails: one line and no other read.
    __Setup(HUB_KIND_USB2, HUB_PORT_STATUS_OVERCURRENT);
    g_hub.HubCharacteristics = OC_MODE_PORT;
    g_hub.PowerOnDelay = 50;
    g_port.Change = HUB_PORT_CHANGE_OVERCURRENT;
    g_port.FailRequest = 8;
    __Interrupt(1);
    CHECK(__Count(REQUEST_GET_STATUS) == 3 && g_errors == 1);
    CHECK(strstr(g_logText, "reading the status of port 1 after an over-current failed") != NULL);

    // A hub in global mode handles its ports together, so here the change of
    // the port is only cleared.
    __Setup(HUB_KIND_USB2, 0x0101);
    g_port.Change = HUB_PORT_CHANGE_OVERCURRENT;
    __Interrupt(1);
    CHECK(__ClearedOnce(HUB_FEATURE_C_PORT_OVER_CURRENT) && g_port.RequestCount == 2 && g_errors == 0);
    puts("USB hub ports: over-current of a port cleared once, power back after 100 ms, no wait for its end passed");
}

static void
__TestHubChanges(void)
{
    static const enum Request single[] = { REQUEST_HUB_STATUS, REQUEST_HUB_CLEAR };
    static const uint16_t     otherModes[] = { OC_MODE_PORT, OC_MODE_NONE };
    enum Request              global[3 * TEST_PORTS + 8];
    int                       count;

    // The requests of a hub in global mode: every port is reported as gone,
    // the change is cleared, the hub cools down, all ports get power and are
    // scanned, and the hub status is read once more.
    count = 0;
    global[count++] = REQUEST_HUB_STATUS;
    for (int i = 0; i < TEST_PORTS; i++) {
        global[count++] = REQUEST_PORT_ERROR;
    }
    global[count++] = REQUEST_HUB_CLEAR;
    global[count++] = REQUEST_SLEEP;
    for (int i = 0; i < TEST_PORTS; i++) {
        global[count++] = REQUEST_POWER;
    }
    global[count++] = REQUEST_SLEEP;
    for (int i = 0; i < TEST_PORTS; i++) {
        global[count++] = REQUEST_GET_STATUS;
    }
    global[count++] = REQUEST_HUB_STATUS;

    for (int stays = 0; stays < 2; stays++) {
        __Setup(HUB_KIND_USB2, 0);
        g_hub.PowerOnDelay = 50;
        g_port.PoweredStatus = 0x0100;
        g_port.HubStatus = HUB_STATUS_OVERCURRENT_ACTIVE;
        g_port.HubChange = HUB_CHANGE_OVERCURRENT;
        g_port.KeepHubOverCurrent = stays != 0;
        __HubInterrupt();
        CHECK(__EndsWith(0, global, count));
        for (int i = 0; i < TEST_PORTS; i++) {
            CHECK(g_port.Values[1 + i] == i + 1);
        }
        CHECK(g_port.Values[1 + TEST_PORTS] == HUB_FEATURE_C_HUB_OVER_CURRENT);
        CHECK(g_port.Values[2 + TEST_PORTS] == 500 && g_port.HubChange == 0);
        CHECK(g_errors == stays);
        CHECK((strstr(g_logText, "USB hub 30: the over-current of the hub has not ended") != NULL) == (stays != 0));
    }

    // A hub in another mode reports its ports on their own. Only the change
    // of the hub is cleared.
    for (size_t i = 0; i < sizeof(otherModes) / sizeof(otherModes[0]); i++) {
        __Setup(HUB_KIND_SUPERSPEED, SS_STATUS_ACTIVE);
        g_hub.HubCharacteristics = otherModes[i];
        g_port.HubStatus = HUB_STATUS_OVERCURRENT_ACTIVE;
        g_port.HubChange = HUB_CHANGE_OVERCURRENT;
        __HubInterrupt();
        CHECK(__EndsWith(0, single, 2) && g_port.Values[1] == HUB_FEATURE_C_HUB_OVER_CURRENT);
        CHECK(g_port.HubChange == 0 && g_errors == 0);
    }

    // The clear fails: it is logged and not repeated, and the ports still get
    // their power back.
    __Setup(HUB_KIND_USB2, 0);
    g_hub.PowerOnDelay = 50;
    g_port.HubChange = HUB_CHANGE_OVERCURRENT;
    g_port.FailRequest = 2 + TEST_PORTS;
    __HubInterrupt();
    CHECK(__Count(REQUEST_HUB_CLEAR) == 1 && __Count(REQUEST_POWER) == TEST_PORTS && g_errors == 1);
    CHECK(strstr(g_logText, "clearing the over-current change of the hub failed") != NULL);

    // The last read of the hub status fails: one line and no other read.
    __Setup(HUB_KIND_USB2, 0);
    g_hub.PowerOnDelay = 50;
    g_port.HubChange = HUB_CHANGE_OVERCURRENT;
    g_port.FailRequest = count;
    __HubInterrupt();
    CHECK(__Count(REQUEST_HUB_STATUS) == 2 && g_errors == 1);
    CHECK(strstr(g_logText, "reading the hub status after an over-current failed") != NULL);

    // The local power change is cleared once, and nothing else is done. A
    // clear that fails is logged.
    for (int fails = 0; fails < 2; fails++) {
        __Setup(HUB_KIND_USB2, 0x0101);
        g_port.HubStatus = HUB_STATUS_LOCAL_POWER_ACTIVE;
        g_port.HubChange = HUB_CHANGE_LOCAL_POWER;
        g_port.FailRequest = fails ? 2 : 0;
        __HubInterrupt();
        CHECK(__EndsWith(0, single, 2) && g_port.Values[1] == HUB_FEATURE_C_HUB_LOCAL_POWER);
        CHECK(g_port.HubChange == (fails ? HUB_CHANGE_LOCAL_POWER : 0) && g_errors == fails);
    }
    puts("USB hub ports: over-current and local power changes of the hub cleared once, ports of a hub in global mode "
         "removed and powered again passed");
}

static void
__TestContract(void)
{
    struct gracht_message message = { 0 };
    UsbDevice_t*          device;
    HubDevice_t*          hub;

    // The handlers find a hub in the list of main.c.
    device = calloc(1, sizeof(UsbDevice_t));
    CHECK(device != NULL);
    device->Base.Id = TEST_HUB_ID;
    device->DeviceContext.speed = USBSPEED_SUPER;
    hub = HubDeviceCreate(device);
    CHECK(hub != NULL && hub->Kind == HUB_KIND_SUPERSPEED);
    hub->PortCount = TEST_PORTS;
    list_append(&g_devices, &hub->Header);

    // A hub that is still set up or that leaves serves no request.
    for (int state = HUB_DEVICE_STARTING; state <= HUB_DEVICE_LEAVING; state++) {
        if (state == HUB_DEVICE_READY) {
            continue;
        }
        hub->RunState = (enum HubDeviceState)state;
        memset(&g_port, 0, sizeof(g_port));
        ctt_usbhub_query_port_invocation(&message, TEST_HUB_ID, 1);
        CHECK(g_answerStatus == OS_ENOENT);
        ctt_usbhub_reset_port_invocation(&message, TEST_HUB_ID, 1);
        CHECK(g_answerStatus == OS_ENOENT);
        ctt_usbhub_disable_port_invocation(&message, TEST_HUB_ID, 1);
        CHECK(g_answerStatus == OS_ENOENT && g_port.RequestCount == 0);
    }
    hub->RunState = HUB_DEVICE_READY;

    // A powered SuperSpeed port with a device: bit 9 is set, and the device
    // is a SuperSpeed device, not a low-speed one.
    memset(&g_port, 0, sizeof(g_port));
    g_port.Status = SS_STATUS_ACTIVE;
    ctt_usbhub_query_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerStatus == OS_EOK && g_answerPort.Connected == 1 && g_answerPort.Enabled == 1);
    CHECK(g_answerPort.Speed == USBSPEED_SUPER);
    g_port.Status = SS_STATUS_EMPTY;
    ctt_usbhub_query_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerPort.Connected == 0 && g_answerPort.Enabled == 0);

    // A reset answers with the port after it.
    g_port.Status = SS_STATUS_ACTIVE;
    g_port.Hot = (struct ResetOutcome) { 1, SS_STATUS_ACTIVE, HUB_PORT_CHANGE_RESET };
    ctt_usbhub_reset_port_invocation(&message, TEST_HUB_ID, 2);
    CHECK(g_answerStatus == OS_EOK && g_answerPort.Connected == 1 && g_answerPort.Speed == USBSPEED_SUPER);
    g_port.Hot = (struct ResetOutcome) { 1, SS_STATUS_EMPTY, HUB_PORT_CHANGE_RESET };
    ctt_usbhub_reset_port_invocation(&message, TEST_HUB_ID, 2);
    CHECK(g_answerStatus == OS_ENOENT);

    // A SuperSpeed port is disabled by suspending its link: SET_FEATURE of
    // PORT_LINK_STATE with U3 above the port number. The port stays
    // enabled, so its status is not read back.
    memset(&g_port, 0, sizeof(g_port));
    g_port.Status = SS_STATUS_ACTIVE;
    ctt_usbhub_disable_port_invocation(&message, TEST_HUB_ID, 3);
    CHECK(g_answerStatus == OS_EOK && g_port.RequestCount == 1 && g_port.Requests[0] == REQUEST_LINK_STATE);
    CHECK(g_port.LinkStateIndex == (3 | (3 << 8)) && g_port.StatusReads == 0);
    g_port.FailRequest = g_port.Total + 1;
    ctt_usbhub_disable_port_invocation(&message, TEST_HUB_ID, 3);
    CHECK(g_answerStatus == OS_EDEVFAULT);
    ctt_usbhub_disable_port_invocation(&message, TEST_HUB_ID + 1, 3);
    CHECK(g_answerStatus == OS_ENOENT);

    // A USB 2 hub: the speed bits are read, and a port is disabled by
    // clearing its enable, which must show in the status afterwards.
    hub->Kind = HUB_KIND_USB2;
    memset(&g_port, 0, sizeof(g_port));
    g_port.Status = 0x0303;
    ctt_usbhub_query_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerPort.Speed == USBSPEED_LOW && g_answerPort.Connected == 1);
    g_port.Status = 0x0503;
    ctt_usbhub_query_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerPort.Speed == USBSPEED_HIGH);
    g_port.Status = 0x0103;
    ctt_usbhub_query_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerPort.Speed == USBSPEED_FULL);
    g_port.RequestCount = 0;
    ctt_usbhub_disable_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerStatus == OS_EOK && g_port.Requests[0] == REQUEST_CLEAR);
    CHECK(g_port.Values[0] == HUB_FEATURE_PORT_ENABLE && __Count(REQUEST_LINK_STATE) == 0);
    CHECK(g_port.Requests[1] == REQUEST_GET_STATUS && !(g_port.Status & HUB_PORT_STATUS_ENABLED));
    g_port.Status = 0x0103;
    g_port.KeepEnabled = true;
    ctt_usbhub_disable_port_invocation(&message, TEST_HUB_ID, 1);
    CHECK(g_answerStatus == OS_EBUSY);

    list_remove(&g_devices, &hub->Header);
    free(hub);
    free(device);
    puts("USB hub ports: a powered SuperSpeed port is not taken for a low-speed device, a SuperSpeed port is "
         "disabled through link state U3 and a USB 2 port by its enable passed");
}

// Ends a hub. transferId is UUID_INVALID for a hub whose transfer was never
// started.
static void
__EndHub(
    _In_ uuid_t  transferId,
    _In_ oserr_t dequeueResult)
{
    UsbDevice_t* device = calloc(1, sizeof(UsbDevice_t));
    HubDevice_t* hub;

    CHECK(device != NULL);
    device->Base.Id = TEST_HUB_ID;
    hub = HubDeviceCreate(device);
    CHECK(hub != NULL);
    hub->Registration = HUB_REGISTERED;
    hub->TransferId = transferId;
    hub->Buffer     = (uintptr_t*)&g_statusBuffer[0];

    g_dequeueResult = dequeueResult;
    g_dequeues = g_freedBuffers = g_eventsStopped = g_unregistered = 0;
    g_logText[0] = '\0';
    g_warnings = 0;
    g_errors = 0;
    HubDeviceStop(hub, DeviceRemoveLeaving);
    HubDeviceDestroy(hub);
    CHECK(g_eventsStopped == 1 && g_unregistered == 1 && g_errors == 0);
}

static void
__TestEnd(void)
{
    static const oserr_t errors[] = { OS_EBUSY, OS_EUNKNOWN, OS_EPROTOCOL, OS_ENOENT };

    // The controller has ended the transfer.
    __EndHub(23, OS_EOK);
    CHECK(g_dequeues == 1 && g_freedBuffers == 1 && g_warnings == 0);

    // The transfer was never started, so there is nothing to end.
    __EndHub(UUID_INVALID, OS_EBUSY);
    CHECK(g_dequeues == 0 && g_freedBuffers == 1 && g_warnings == 0);

    // Nobody knows whether the controller has stopped, so the buffer is kept.
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        __EndHub(23, errors[i]);
        CHECK(g_dequeues == 1 && g_freedBuffers == 0 && g_warnings == 1);
        CHECK(strstr(g_logText, "USB hub 30: ending the status transfer failed") != NULL);
    }
    puts("USB hub ports: the end of a hub frees its buffer only when the controller has ended the transfer passed");
}

int
main(void)
{
    __TestPortState();
    __TestKind();
    __TestResetUsb2();
    __TestResetSuperSpeed();
    __TestChanges();
    __TestPortOverCurrent();
    __TestHubChanges();
    __TestContract();
    __TestEnd();
    puts("USB hub port tests passed");
    return 0;
}
