// Production HID setup and report handling with a device that exposes its HID
// descriptor only in the configuration, as QEMU and physical devices may do.
#include "../modules/input/hid-usb/functions.c"
#include "../modules/input/hid-usb/hid.c"
#include "../modules/input/hid-common/hid.c"
#include "../modules/input/hid-common/report_parser.c"
#include "../modules/input/hid-common/report_handler.c"
#include <stdarg.h>
#include <stdio.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("line %d: %s\n", __LINE__, #condition); \
        __PrintLines(); \
        exit(1); \
    } \
} while (0)

// Every log line of the driver, with its level, in order. The tests check
// the exact text of the lines at debug level and above.
#define LINE_MAX_COUNT  128
#define LINE_MAX_LENGTH 256
static char         g_lines[LINE_MAX_COUNT][LINE_MAX_LENGTH];
static int          g_lineLevels[LINE_MAX_COUNT];
static unsigned int g_lineCount;

static void
__PrintLines(void)
{
    for (unsigned int i = 0; i < g_lineCount; i++) {
        printf("  [%d] %s\n", g_lineLevels[i], g_lines[i]);
    }
}

static const uint8_t g_report[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xc0
};
static const uint8_t g_configuration[] = {
    9, USB_DESCRIPTOR_CONFIG, 34, 0, 1, 1, 0, 0x80, 50,
    9, USB_DESCRIPTOR_INTERFACE, 2, 1, 1, USB_CLASS_HID, 1, 1, 0,
    9, DESCRIPTOR_TYPE_HID, 0x11, 1, 0, 1, DESCRIPTOR_TYPE_REPORT, sizeof(g_report), 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x81, 3, 8, 0, 10
};
static unsigned int g_requests;
static unsigned int g_buttonEvents;
static uuid_t       g_eventDevice = 91;
static uint8_t      g_keys[16];
static uint16_t     g_modifiers[16];
static unsigned int g_cursorEvents;
static int16_t      g_cursor[16][3];
static int          g_failConfiguration;

// Runs whenever the driver waits for an answer of the USB controller. A test
// can let other jobs run there.
static void (*g_waitHook)(void);

static void
__Wait(void)
{
    if (g_waitHook != NULL) {
        g_waitHook();
    }
}

// The device that UsbExecutePacket and UsbGetActiveConfigDescriptor answer
// for. It starts as the configuration and report above, on interface 2.
static struct {
    const uint8_t* Configuration;
    size_t         ConfigurationLength;
    const uint8_t* Report;
    size_t         ReportLength;
    uint8_t        Interface;
    uint8_t        Protocol;          // Answer to GET_PROTOCOL.
    int            RefuseGetProtocol;
    int            RefuseSetProtocol;
    int            RefuseSetIdle;
    unsigned int   SetProtocols;
} g_device = { g_configuration, sizeof(g_configuration), g_report, sizeof(g_report), 2,
               HID_DEVICE_PROTOCOL_REPORT, 0, 0, 0, 0 };

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*       format,
    ...)
{
    va_list arguments;

    // The trace lines of the parser are many. Of the trace lines, only the
    // event lines ("HID <id>: ...") are kept.
    CHECK(g_lineCount < LINE_MAX_COUNT);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], LINE_MAX_LENGTH, format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_TRACE && strncmp(g_lines[g_lineCount], "HID ", 4) != 0) {
        return;
    }
    g_lineLevels[g_lineCount++] = (int)level;
}

enum USBTransferCode
UsbExecutePacket(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                buffer)
{
    (void)context;
    __Wait();
    g_requests++;
    if (direction & USBPACKET_DIRECTION_CLASS) {
        CHECK(index == g_device.Interface);
        if (type == HID_GET_PROTOCOL) {
            CHECK(valueLow == 0 && length == 1);
            if (g_device.RefuseGetProtocol) {
                return USBTRANSFERCODE_STALL;
            }
            *(uint8_t*)buffer = g_device.Protocol;
            return USBTRANSFERCODE_SUCCESS;
        }
        if (type == HID_SET_PROTOCOL) {
            CHECK(valueLow == HID_DEVICE_PROTOCOL_REPORT && length == 0);
            g_device.SetProtocols++;
            return g_device.RefuseSetProtocol ? USBTRANSFERCODE_STALL : USBTRANSFERCODE_SUCCESS;
        }
        CHECK(type == HID_SET_IDLE && valueLow == 0 && length == 0);
        return g_device.RefuseSetIdle ? USBTRANSFERCODE_STALL : USBTRANSFERCODE_SUCCESS;
    }

    CHECK(valueLow == 0);
    if (type == USBPACKET_TYPE_GET_DESC && valueHigh == USB_DESCRIPTOR_CONFIG) {
        CHECK(direction == USBPACKET_DIRECTION_IN && index == 0);
        CHECK(length == g_device.ConfigurationLength);
        if (g_failConfiguration) {
            return USBTRANSFERCODE_STALL;
        }
        memcpy(buffer, g_device.Configuration, length);
    } else if (type == USBPACKET_TYPE_GET_DESC && valueHigh == DESCRIPTOR_TYPE_REPORT) {
        CHECK(direction == (USBPACKET_DIRECTION_INTERFACE | USBPACKET_DIRECTION_IN));
        CHECK(index == g_device.Interface && length == g_device.ReportLength);
        memcpy(buffer, g_device.Report, length);
    } else {
        // In particular, a standalone GET_DESCRIPTOR(HID) must never be sent.
        CHECK(0);
    }
    return USBTRANSFERCODE_SUCCESS;
}

gracht_server_t*
__crt_get_module_server(void)
{
    return NULL;
}

int
ctt_input_event_button_event_all(
    _In_ gracht_server_t* server,
    _In_ uuid_t           device,
    _In_ uint8_t          key,
    _In_ uint16_t         modifiers)
{
    CHECK(server == NULL && device == g_eventDevice && g_buttonEvents < 16);
    g_keys[g_buttonEvents] = key;
    g_modifiers[g_buttonEvents++] = modifiers;
    return 0;
}

int
ctt_input_event_cursor_event_all(
    _In_ gracht_server_t* server,
    _In_ uuid_t           device,
    _In_ uint16_t         flags,
    _In_ int16_t          x,
    _In_ int16_t          y,
    _In_ int16_t          z)
{
    CHECK(server == NULL && device == g_eventDevice && flags == 0 && g_cursorEvents < 16);
    g_cursor[g_cursorEvents][0] = x;
    g_cursor[g_cursorEvents][1] = y;
    g_cursor[g_cursorEvents++][2] = z;
    return 0;
}

// The USB host side of hid.c. The interrupt buffer is a plain array, and
// the transfer calls record what the driver asked for.
static uint8_t                 g_interruptBuffer[HID_INTERRUPT_BUFFER_SIZE];
static int                     g_bufferAllocated;
static size_t                  g_transferLength;
static unsigned int            g_queuedTransfers;
static unsigned int            g_dequeues;

// The requests of a stall recovery in the order they were sent: C clears the halt
// on the device, E resets the endpoint, P starts the transfer again.
static char                    g_sent[32];
static enum USBTransferCode    g_clearResult = USBTRANSFERCODE_SUCCESS;
static oserr_t                 g_endpointResult = OS_EOK;
static oserr_t                 g_restartResult = OS_EOK;
static oserr_t                 g_dequeueResult = OS_EOK;
static int                     g_failQueue;
static unsigned int            g_subscribes;
static unsigned int            g_unsubscribes;
static unsigned int            g_stallRecoveries;
static usb_endpoint_descriptor_t g_endpoint;
static usb_device_interface_setting_t g_setting;
static usb_device_interface_t  g_interface;

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
ctt_usbhost_subscribe(
    _In_ gracht_client_t*                client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    g_subscribes++;
    return 0;
}

int
ctt_usbhost_unsubscribe(
    _In_ gracht_client_t*                client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    g_unsubscribes++;
    return 0;
}

// Every test device has its HID interface in alternate setting 0, which the
// driver uses without selecting it.
enum USBTransferCode
UsbSetInterface(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               interfaceNumber,
    _In_ uint8_t               alternateSetting)
{
    (void)context; (void)interfaceNumber; (void)alternateSetting;
    CHECK(false);
    return USBTRANSFERCODE_STALL;
}

// The parsed configuration holds the one interface of the configuration
// bytes in g_device, with its interrupt endpoint.
enum USBTransferCode
UsbGetActiveConfigDescriptor(
    _In_ usb_device_context_t*       context,
    _In_ usb_device_configuration_t* configuration)
{
    const uint8_t* bytes = g_device.Configuration;
    (void)context;

    __Wait();
    memset(configuration, 0, sizeof(*configuration));
    memcpy(&configuration->base, bytes, sizeof(configuration->base));
    memcpy(&g_setting.base, bytes + 9, sizeof(g_setting.base));
    // The endpoint descriptor in the configuration has 7 bytes, without the
    // two audio fields at the end of the structure.
    memset(&g_endpoint, 0, sizeof(g_endpoint));
    memcpy(&g_endpoint, bytes + 27, 7);
    g_setting.endpoints = &g_endpoint;
    g_interface.settings = &g_setting;
    g_interface.settings_count = 1;
    configuration->interfaces = &g_interface;
    return USBTRANSFERCODE_SUCCESS;
}

void
UsbFreeConfigDescriptor(
    _In_ usb_device_configuration_t* configuration)
{
    (void)configuration;
}

oserr_t
UsbEndpointReset(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               endpointAddress)
{
    (void)context;
    CHECK(endpointAddress == 1 && strlen(g_sent) + 1 < sizeof(g_sent));
    strcat(g_sent, "E");
    __Wait();
    return g_endpointResult;
}

enum USBTransferCode
UsbClearFeature(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               target,
    _In_ uint16_t              index,
    _In_ uint16_t              feature)
{
    (void)context;
    CHECK(target == USBPACKET_DIRECTION_ENDPOINT && index == 1 && feature == USB_FEATURE_HALT);
    CHECK(strlen(g_sent) + 1 < sizeof(g_sent));
    strcat(g_sent, "C");
    __Wait();
    return g_clearResult;
}

BufferPool_t*
UsbRetrievePool(void)
{
    return (BufferPool_t*)&g_bufferAllocated;
}

oserr_t
BufferPoolAllocate(
    _In_  BufferPool_t* pool,
    _In_  size_t        length,
    _Out_ void**        addressOut)
{
    (void)pool;
    CHECK(length == sizeof(g_interruptBuffer) && !g_bufferAllocated);
    g_bufferAllocated = 1;
    memset(g_interruptBuffer, 0, sizeof(g_interruptBuffer));
    *addressOut = g_interruptBuffer;
    return OS_EOK;
}

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    (void)pool;
    CHECK(address == g_interruptBuffer && g_bufferAllocated);
    g_bufferAllocated = 0;
    return OS_EOK;
}

uuid_t
BufferPoolHandle(
    _In_ BufferPool_t* pool)
{
    (void)pool;
    return 7;
}

size_t
BufferPoolOffset(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    (void)pool;
    (void)address;
    return 0;
}

void
UsbTransferInitialize(
    _In_ USBTransfer_t*             transfer,
    _In_ usb_device_context_t*      device,
    _In_ usb_endpoint_descriptor_t* endpoint,
    _In_ enum USBTransferType       type,
    _In_ enum USBTransferDirection  direction,
    _In_ unsigned int               flags,
    _In_ uuid_t                     dataBufferHandle,
    _In_ size_t                     dataBufferOffset,
    _In_ size_t                     dataLength)
{
    (void)transfer;
    (void)device;
    (void)flags;
    CHECK(endpoint != NULL && type == USBTRANSFER_TYPE_INTERRUPT && direction == USBTRANSFER_DIRECTION_IN);
    CHECK(dataBufferHandle == 7 && dataBufferOffset == 0);
    g_transferLength = dataLength;
}

oserr_t
UsbTransferQueuePeriodic(
    _In_  usb_device_context_t* context,
    _In_  USBTransfer_t*        transfer,
    _Out_ uuid_t*               transferIdOut)
{
    (void)context;
    (void)transfer;
    __Wait();
    if (g_failQueue) {
        return OS_ENOENT;
    }
    g_queuedTransfers++;
    *transferIdOut = 33;
    return OS_EOK;
}

oserr_t
UsbTransferDequeuePeriodic(
    _In_ usb_device_context_t* context,
    _In_ uuid_t                transferId)
{
    (void)context;
    CHECK(transferId == 33);
    g_dequeues++;
    __Wait();
    return g_dequeueResult;
}

oserr_t
UsbTransferResetPeriodic(
    _In_ usb_device_context_t* context,
    _In_ uuid_t                transferId)
{
    (void)context;
    CHECK(transferId == 33 && strlen(g_sent) + 1 < sizeof(g_sent));
    strcat(g_sent, "P");
    __Wait();
    g_stallRecoveries++;
    return g_restartResult;
}

static void
__TestDescriptorBounds(void)
{
    HIDDevice_t        device = { .InterfaceId = 2, .InterfaceSetting = 1 };
    UsbHidDescriptor_t descriptor;
    uint8_t            bytes[sizeof(g_configuration)];
    uint8_t            multiple[] = {
        9, USB_DESCRIPTOR_CONFIG, 48, 0, 2, 1, 0, 0x80, 50,
        9, USB_DESCRIPTOR_INTERFACE, 0, 0, 0, USB_CLASS_HID, 0, 0, 0,
        9, DESCRIPTOR_TYPE_HID, 0x11, 1, 0, 1, DESCRIPTOR_TYPE_REPORT, 99, 0,
        9, USB_DESCRIPTOR_INTERFACE, 2, 1, 0, USB_CLASS_HID, 0, 0, 0,
        12, DESCRIPTOR_TYPE_HID, 0x11, 1, 0, 2, 0x23, 5, 0,
        DESCRIPTOR_TYPE_REPORT, sizeof(g_report), 0
    };

    memcpy(bytes, g_configuration, sizeof(bytes));
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_EOK);
    CHECK(descriptor.ClassDescriptorLength == sizeof(g_report));
    CHECK(__FindHidDescriptor(multiple, sizeof(multiple), &device, &descriptor) == OS_EOK);
    CHECK(descriptor.ClassDescriptorLength == sizeof(g_report));
    device.InterfaceId = 0;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_ENOENT);
    device.InterfaceId = 2;
    device.InterfaceSetting = 0;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_ENOENT);
    device.InterfaceSetting = 1;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes) - 1, &device, &descriptor) == OS_EINVALPARAMS);
    bytes[18] = 0;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_EINVALPARAMS);
    bytes[18] = 255;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_EINVALPARAMS);
    bytes[18] = 9;
    bytes[23] = 2;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_EINVALPARAMS);
    bytes[23] = 1;
    bytes[24] = 0x23;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_ENOENT);
    bytes[24] = DESCRIPTOR_TYPE_REPORT;
    bytes[25] = 0;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_EINVALPARAMS);
    memcpy(bytes, g_configuration, sizeof(bytes));
    bytes[14] = 0xff;
    CHECK(__FindHidDescriptor(bytes, sizeof(bytes), &device, &descriptor) == OS_ENOENT);
}

static void
__TestSetupAndKeyboardReports(void)
{
    UsbDevice_t base = { .Base.Id = 91,
        .DeviceContext.configuration_length = sizeof(g_configuration) };
    HIDDevice_t device = { .Base = &base, .InterfaceId = 2, .InterfaceSetting = 1,
        .CurrentProtocol = HID_DEVICE_PROTOCOL_REPORT, .RunState = HID_DEVICE_READY };
    uintptr_t   storage[3] = { 0 };
    uint8_t*    reports = (uint8_t*)storage;

    CHECK(HidSetupGeneric(&device) == OS_EOK);
    CHECK(g_requests == 3 && device.State.ReportLength == 8 && device.State.Collection != NULL);
    device.Buffer = storage;
    device.BufferSize = sizeof(storage);
    reports[2] = 0x05;
    HidInterrupt(&device, USBTRANSFERCODE_SUCCESS, 0);
    HidInterrupt(&device, USBTRANSFERCODE_SUCCESS, 8);
    CHECK(g_buttonEvents == 2 && g_keys[0] == VK_B && g_keys[1] == VK_B);
    CHECK(g_modifiers[0] == 0 && g_modifiers[1] == VK_MODIFIER_RELEASED);
    HIDStateDestroy(&device.State);

    g_failConfiguration = 1;
    CHECK(HidSetupGeneric(&device) == OS_EUNKNOWN);
}

// A boot mouse: three buttons, then X and Y as relative 8-bit values.
static const uint8_t g_mouseReport[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
    0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00,
    0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x05,
    0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0xC0
};

// Two top-level collections: the mouse above as report 1, and a consumer
// control with one 16-bit usage as report 2.
static const uint8_t g_pointerConsumerReport[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01,
    0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00,
    0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x05,
    0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02,
    0x19, 0x00, 0x2A, 0x3C, 0x02, 0x15, 0x00, 0x26, 0x3C, 0x02,
    0x95, 0x01, 0x75, 0x10, 0x81, 0x00, 0xC0
};

static uint8_t g_builtConfiguration[34];

// Makes g_device a device with one HID interface (number 0) that has the
// given report descriptor and an interrupt endpoint 0x81 with the given
// packet size, and clears what the earlier tests recorded.
static void
__UseDevice(
    _In_ const uint8_t* report,
    _In_ size_t         reportLength,
    _In_ uint8_t        subclass,
    _In_ uint8_t        protocol,
    _In_ uint16_t       packetSize)
{
    const uint8_t bytes[sizeof(g_builtConfiguration)] = {
        9, USB_DESCRIPTOR_CONFIG, 34, 0, 1, 1, 0, 0x80, 50,
        9, USB_DESCRIPTOR_INTERFACE, 0, 0, 1, USB_CLASS_HID, subclass, protocol, 0,
        9, DESCRIPTOR_TYPE_HID, 0x11, 1, 0, 1, DESCRIPTOR_TYPE_REPORT,
        (uint8_t)reportLength, (uint8_t)(reportLength >> 8),
        7, USB_DESCRIPTOR_ENDPOINT, 0x81, USB_ENDPOINT_INTERRUPT,
        (uint8_t)packetSize, (uint8_t)(packetSize >> 8), 10
    };

    memcpy(g_builtConfiguration, bytes, sizeof(bytes));
    memset(&g_device, 0, sizeof(g_device));
    g_device.Configuration = g_builtConfiguration;
    g_device.ConfigurationLength = sizeof(g_builtConfiguration);
    g_device.Report = report;
    g_device.ReportLength = reportLength;
    g_device.Protocol = HID_DEVICE_PROTOCOL_REPORT;
    g_failConfiguration = 0;
    g_requests = 0;
    g_buttonEvents = 0;
    g_cursorEvents = 0;
    g_lineCount = 0;
    g_transferLength = 0;
    g_stallRecoveries = 0;
    g_dequeues = 0;
}

// Sets a device up as main.c does. The driver frees the description with the
// device, so it gets a copy.
static HIDDevice_t*
__StartDevice(
    _In_ UsbDevice_t* base)
{
    UsbDevice_t* description = malloc(sizeof(UsbDevice_t));
    HIDDevice_t* device;

    CHECK(description != NULL);
    base->DeviceContext.configuration_length = sizeof(g_builtConfiguration);
    g_eventDevice = base->Base.Id;
    *description = *base;
    description->Base.Identification.Product = strdup("test device");
    device = HIDDeviceCreate(description);
    CHECK(device != NULL && device->RunState == HID_DEVICE_STARTING);
    CHECK(HIDDeviceSetup(device) == OS_EOK);
    device->RunState = HID_DEVICE_READY;
    return device;
}

// Ends a device as the unload does.
static void
__EndDevice(
    _In_ HIDDevice_t* device)
{
    device->RunState = HID_DEVICE_LEAVING;
    HIDDeviceStop(device, DeviceRemoveLeaving);
    CHECK(g_dequeues == 1 && !g_bufferAllocated);
    HIDDeviceDestroy(device);
}

// Counts the lines of one level.
static unsigned int
__CountLines(
    _In_ int level)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        if (g_lineLevels[i] == level) {
            count++;
        }
    }
    return count;
}

// Counts the lines of one level with exactly this text.
static unsigned int
__CountLine(
    _In_ int         level,
    _In_ const char* text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        if (g_lineLevels[i] == level && strcmp(g_lines[i], text) == 0) {
            count++;
        }
    }
    return count;
}

static void
__TestKeyboardLines(void)
{
    UsbDevice_t  base = { .Base.Id = 14, .Base.VendorId = 0x0627, .Base.ProductId = 0x0001 };
    HIDDevice_t* device;
    char         line[LINE_MAX_LENGTH];

    // Firmware left the keyboard in boot protocol, so it gets SET_PROTOCOL.
    __UseDevice(g_report, sizeof(g_report), HID_SUBCLASS_BOOT, HID_PROTOCOL_KEYBOARD, 8);
    g_device.Protocol = HID_DEVICE_PROTOCOL_BOOT;
    device = __StartDevice(&base);
    CHECK(device != NULL && g_queuedTransfers == 1 && g_transferLength == 0x400);
    CHECK(g_device.SetProtocols == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 14: usb 0627:0001 interface 0, keyboard, 1 report, up to 8 bytes") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // The first report presses A, and its line names usage 0x4.
    g_interruptBuffer[2] = 0x04;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 0);
    CHECK(g_buttonEvents == 1 && g_keys[0] == VK_A && g_modifiers[0] == 0);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 2);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 14: first input report, 8 bytes, key usage 0x4") == 1);
    snprintf(line, sizeof(line), "HID 14: key 0x%x down, usage 0x4, modifiers 0x0", VK_A);
    CHECK(__CountLine(OSSYSLOGLEVEL_TRACE, line) == 1);

    // Release A, press left shift and B, release both. Later reports log
    // nothing above trace level.
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 8);
    g_interruptBuffer[16] = 0x02;
    g_interruptBuffer[18] = 0x05;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 16);
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 24);
    CHECK(g_buttonEvents == 6 && g_keys[1] == VK_A && g_modifiers[1] == VK_MODIFIER_RELEASED);
    CHECK(g_keys[2] == VK_LSHIFT && g_modifiers[2] == VK_MODIFIER_LSHIFT && g_keys[3] == VK_B);
    snprintf(line, sizeof(line), "HID 14: key 0x%x up, usage 0x4, modifiers 0x%x", VK_A, VK_MODIFIER_RELEASED);
    CHECK(__CountLine(OSSYSLOGLEVEL_TRACE, line) == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 2);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    __EndDevice(device);
    CHECK(!g_bufferAllocated);
}

static void
__TestPointerLines(void)
{
    UsbDevice_t  base = { .Base.Id = 15, .Base.VendorId = 0x046d, .Base.ProductId = 0xc077 };
    HIDDevice_t* device;
    char         line[LINE_MAX_LENGTH];

    // A mouse that refuses SET_IDLE is normal and gets no warning.
    __UseDevice(g_mouseReport, sizeof(g_mouseReport), HID_SUBCLASS_BOOT, HID_PROTOCOL_MOUSE, 4);
    g_device.RefuseSetIdle = 1;
    device = __StartDevice(&base);
    CHECK(device != NULL && g_transferLength == 0x400 && g_device.SetProtocols == 0);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 15: usb 046d:c077 interface 0, pointer, 1 report, up to 3 bytes") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // Left button and a move of 5, -5. A pointer's line names no key.
    g_interruptBuffer[0] = 0x01;
    g_interruptBuffer[1] = 5;
    g_interruptBuffer[2] = 0xFB;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 0);
    CHECK(g_buttonEvents == 1 && g_keys[0] == VK_LBUTTON && g_modifiers[0] == 0);
    CHECK(g_cursorEvents == 1 && g_cursor[0][0] == 5 && g_cursor[0][1] == -5 && g_cursor[0][2] == 0);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 15: first input report, 3 bytes") == 1);
    snprintf(line, sizeof(line), "HID 15: button 0x%x down", VK_LBUTTON);
    CHECK(__CountLine(OSSYSLOGLEVEL_TRACE, line) == 1);
    CHECK(__CountLine(OSSYSLOGLEVEL_TRACE, "HID 15: pointer x=5, y=-5, z=0") == 1);

    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 4);
    CHECK(g_buttonEvents == 2 && g_modifiers[1] == VK_MODIFIER_RELEASED && g_cursorEvents == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 2);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    __EndDevice(device);
}

// A mouse as many models with extra buttons describe it: five buttons, two vendor
// bytes, the wheel in 8 bits in an item of its own, X and Y in 16 bits, and a vendor
// feature report. The input report has 8 bytes.
static const uint8_t g_wheelReport[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x05, 0x81, 0x02, 0x75, 0x01, 0x95, 0x03, 0x81, 0x03,
    0x06, 0x00, 0xFF, 0x09, 0x40, 0x75, 0x08, 0x95, 0x02, 0x15, 0x81, 0x25, 0x7F, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x09, 0x30, 0x09, 0x31, 0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0x06, 0x00, 0xFF, 0x09, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x5A, 0xB1, 0x01, 0xC0
};

static void
__TestWheel(void)
{
    UsbDevice_t  base = { .Base.Id = 19, .Base.VendorId = 0x1234, .Base.ProductId = 0x5679 };
    HIDDevice_t* device;

    __UseDevice(g_wheelReport, sizeof(g_wheelReport), HID_SUBCLASS_BOOT, HID_PROTOCOL_MOUSE, 8);
    device = __StartDevice(&base);
    CHECK(device != NULL);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 19: usb 1234:5679 interface 0, pointer, 1 report, up to 8 bytes") == 1);

    // A step up, a step down, then a move of 300, -2 without the wheel. The vendor
    // bytes give no event.
    g_interruptBuffer[1] = 0x11;
    g_interruptBuffer[3] = 1;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 0);
    CHECK(g_cursorEvents == 1 && g_cursor[0][0] == 0 && g_cursor[0][1] == 0 && g_cursor[0][2] == 1);
    g_interruptBuffer[11] = 0xFF;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 8);
    CHECK(g_cursorEvents == 2 && g_cursor[1][0] == 0 && g_cursor[1][1] == 0 && g_cursor[1][2] == -1);
    g_interruptBuffer[20] = 0x2C;
    g_interruptBuffer[21] = 0x01;
    g_interruptBuffer[22] = 0xFE;
    g_interruptBuffer[23] = 0xFF;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 16);
    CHECK(g_cursorEvents == 3 && g_cursor[2][0] == 300 && g_cursor[2][1] == -2 && g_cursor[2][2] == 0);

    // A step after the move gives an event and no second line.
    g_interruptBuffer[27] = 1;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 24);
    CHECK(g_cursorEvents == 4 && g_cursor[3][0] == 0 && g_cursor[3][1] == 0 && g_cursor[3][2] == 1);

    // The start line, the first wheel event and the first report, and nothing else.
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 19: first wheel event, z 1") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 3 && g_buttonEvents == 0);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    __EndDevice(device);
}

static void
__TestSeveralReportLines(void)
{
    UsbDevice_t  base = { .Base.Id = 16, .Base.VendorId = 0x1234, .Base.ProductId = 0x5678 };
    HIDDevice_t* device;

    // A 6-byte packet does not divide the 1024-byte buffer, so the transfer
    // covers 170 slots and no slot is cut short at the end.
    __UseDevice(g_pointerConsumerReport, sizeof(g_pointerConsumerReport), HID_SUBCLASS_NONE,
                HID_PROTOCOL_NONE, 6);
    device = __StartDevice(&base);
    CHECK(device != NULL && g_transferLength == 1020 && g_device.SetProtocols == 0);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG,
          "HID 16: usb 1234:5678 interface 0, pointer + consumer control, 2 reports, up to 4 bytes") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // Report 1 moves the pointer. Both top-level collections are handled.
    g_interruptBuffer[0] = 1;
    g_interruptBuffer[1] = 0x01;
    g_interruptBuffer[2] = 5;
    g_interruptBuffer[3] = 0xFB;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 0);
    CHECK(g_cursorEvents == 1 && g_cursor[0][0] == 5 && g_cursor[0][1] == -5);
    CHECK(g_buttonEvents == 1 && g_keys[0] == VK_LBUTTON);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 16: first input report, 4 bytes") == 1);

    // Report 2 is a consumer control usage, which makes no event and no line.
    g_interruptBuffer[6] = 2;
    g_interruptBuffer[7] = 0xE9;
    HidInterrupt(device, USBTRANSFERCODE_SUCCESS, 6);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 2);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    __EndDevice(device);
}

static void
__TestRefusedProtocol(void)
{
    UsbDevice_t  base = { .Base.Id = 17, .Base.VendorId = 0x0627, .Base.ProductId = 0x0001 };
    HIDDevice_t* device;

    // A keyboard that refuses GET_PROTOCOL and SET_PROTOCOL still starts,
    // with one warning.
    __UseDevice(g_report, sizeof(g_report), HID_SUBCLASS_BOOT, HID_PROTOCOL_KEYBOARD, 8);
    g_device.RefuseGetProtocol = 1;
    g_device.RefuseSetProtocol = 1;
    device = __StartDevice(&base);
    CHECK(device != NULL && g_device.SetProtocols == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 1);
    CHECK(__CountLine(OSSYSLOGLEVEL_WARNING,
          "HID 17: the device refused SET_PROTOCOL (report), its reports are read as they come") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    __EndDevice(device);
}

static void
__TestFailedTransfers(void)
{
    UsbDevice_t  base = { .Base.Id = 18, .Base.VendorId = 0x0627, .Base.ProductId = 0x0001 };
    HIDDevice_t* device;
    char         line[LINE_MAX_LENGTH];

    // 8-byte reports on 4-byte packets give one warning at the start.
    __UseDevice(g_report, sizeof(g_report), HID_SUBCLASS_NONE, HID_PROTOCOL_NONE, 4);
    device = __StartDevice(&base);
    CHECK(device != NULL);
    CHECK(__CountLine(OSSYSLOGLEVEL_WARNING, "HID 18: reports of up to 8 bytes are longer than the 4-byte "
          "packets of the interrupt endpoint, longer reports are read wrongly") == 1);

    // The controller cancels the transfer of a pulled device. That is no failure.
    HidInterrupt(device, USBTRANSFERCODE_CANCELLED, 0);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 1 && device->FailedTransfers == 0);

    // Failed packets give one warning in all. A stall is only counted here, as
    // clearing it waits for answers.
    HidInterrupt(device, USBTRANSFERCODE_BABBLE, 0);
    HidInterrupt(device, USBTRANSFERCODE_BABBLE, 4);
    HidInterrupt(device, USBTRANSFERCODE_STALL, 8);
    HidInterrupt(device, USBTRANSFERCODE_STALL, 8);
    snprintf(line, sizeof(line), "HID 18: a report transfer failed with code %u, later failures are not logged",
             USBTRANSFERCODE_BABBLE);
    CHECK(__CountLine(OSSYSLOGLEVEL_WARNING, line) == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 2 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(g_stallRecoveries == 0 && device->FailedTransfers == 4);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1 && g_buttonEvents == 0);

    // The recovery sends its three requests in order.
    g_sent[0] = 0;
    HIDDeviceRecoverStall(device);
    CHECK(strcmp(g_sent, "CEP") == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // The xHCI driver has started the transfer again already.
    g_restartResult = OS_EBUSY;
    HIDDeviceRecoverStall(device);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // The endpoint is not halted any more and its transfer is pending. Nothing is
    // left to recover, so no third request follows.
    g_sent[0] = 0;
    g_endpointResult = OS_EINPROGRESS;
    HIDDeviceRecoverStall(device);
    g_endpointResult = OS_EOK;
    CHECK(strcmp(g_sent, "CE") == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // A step that fails is logged and ends the recovery.
    g_restartResult = OS_EUNKNOWN;
    HIDDeviceRecoverStall(device);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR) == 1);
    g_restartResult = OS_EOK;
    g_sent[0] = 0;
    g_endpointResult = OS_ENOENT;
    HIDDeviceRecoverStall(device);
    g_endpointResult = OS_EOK;
    CHECK(strcmp(g_sent, "CE") == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 2);
    g_sent[0] = 0;
    g_clearResult = USBTRANSFERCODE_NORESPONSE;
    HIDDeviceRecoverStall(device);
    g_clearResult = USBTRANSFERCODE_SUCCESS;
    CHECK(strcmp(g_sent, "C") == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 3);
    __EndDevice(device);
}

// hid_removal_test.c includes this file for the device above and has cases of its
// own.
#ifndef HID_REMOVAL_TEST
int
main(void)
{
    __TestDescriptorBounds();
    __TestSetupAndKeyboardReports();
    __TestKeyboardLines();
    __TestPointerLines();
    __TestWheel();
    __TestSeveralReportLines();
    __TestRefusedProtocol();
    __TestFailedTransfers();
    puts("HID setup: configuration-only descriptor, interface/alternate selection, bounds and keyboard press/release passed");
    puts("HID lines: start and first-report lines of a keyboard, a pointer, a wheel and a device with two reports, "
         "refused requests and failed transfers passed");
    return 0;
}
#endif
