// Run the real usbd enumeration of one port against a fake hub and controller,
// and make each step fail in turn. Every failure must give exactly one error
// line that names the port, the step and the reason, leave the port disabled
// and the device removed, and must not try again after a request that ran out
// of time. A device that enumerates gives one debug line with its port, speed,
// vendor and product ID, class, address and device id.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "../services/usbd/devices.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

enum __Step {
    STEP_NONE,
    STEP_FIRST_RESET,
    STEP_INITIAL_DESCRIPTOR,
    STEP_SECOND_RESET,
    STEP_SET_ADDRESS,
    STEP_DEVICE_DESCRIPTOR,
    STEP_STRING,
    STEP_CONFIGURATION,
    STEP_SET_CONFIGURATION,
    STEP_REGISTRATION
};

static enum USBSpeed        g_speed;
static enum __Step          g_failAt;
static enum USBTransferCode g_failCode;
static unsigned int         g_calls[STEP_REGISTRATION + 1];
static unsigned int         g_disables;
static unsigned int         g_detaches;
static unsigned int         g_errors;
static unsigned int         g_warnings;
static unsigned int         g_debugs;
static char                 g_errorLine[256];
static char                 g_debugLine[256];

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format, ...)
{
    va_list arguments;
    char    line[256];

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
        snprintf(g_errorLine, sizeof(g_errorLine), "%s", line);
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    } else if (level == OSSYSLOGLEVEL_DEBUG) {
        g_debugs++;
        snprintf(g_debugLine, sizeof(g_debugLine), "%s", line);
    }
}

static int g_errno;
int* __errno(void) { return &g_errno; }

int
timespec_get(
    _In_ struct timespec* time,
    _In_ int              base)
{
    memset(time, 0, sizeof(*time));
    return base;
}

void
timespec_add(
    _In_  const struct timespec* a,
    _In_  const struct timespec* b,
    _Out_ struct timespec*       result)
{
    (void)b;
    *result = *a;
}

int usched_job_sleep(_In_ const struct timespec* until) { (void)until; return 0; }

oserr_t
UsbHubResetPort(
    _In_ uuid_t               hubDriverId,
    _In_ uuid_t               deviceId,
    _In_ uint8_t              portAddress,
    _In_ USBPortDescriptor_t* portDescriptor)
{
    enum __Step step;

    CHECK(hubDriverId == 73 && deviceId == 10 && portAddress == 3);
    step = g_calls[STEP_FIRST_RESET] == 0 ? STEP_FIRST_RESET : STEP_SECOND_RESET;
    g_calls[step]++;
    *portDescriptor = (USBPortDescriptor_t) { .Speed = g_speed, .Enabled = 1, .Connected = 1 };
    if (g_failAt == step) {
        // The hub driver did not answer the reset request in time.
        return OS_ETIMEOUT;
    }
    return OS_EOK;
}

oserr_t
UsbHubQueryPort(
    _In_ uuid_t               hubDriverId,
    _In_ uuid_t               deviceId,
    _In_ uint8_t              portAddress,
    _In_ USBPortDescriptor_t* portDescriptor)
{
    CHECK(hubDriverId == 73 && deviceId == 10 && portAddress == 3);
    *portDescriptor = (USBPortDescriptor_t) { .Speed = g_speed, .Enabled = 1, .Connected = 1 };
    return OS_EOK;
}

oserr_t
UsbHubDisablePort(
    _In_ uuid_t  hubDriverId,
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    CHECK(hubDriverId == 73 && deviceId == 10 && portAddress == 3);
    g_disables++;
    return OS_EOK;
}

oserr_t
UsbCoreControllerReserveAddress(
    _In_  UsbController_t* controller,
    _Out_ int*             address)
{
    (void)controller;
    *address = 5;
    return OS_EOK;
}

void
UsbCoreControllerReleaseAddress(
    _In_ UsbController_t* controller,
    _In_ int              address)
{
    (void)controller;
    CHECK(address == 5);
}

// Gives the result of a request for one step. The failing step answers with
// g_failCode, every other step succeeds.
static enum USBTransferCode
__Answer(
    _In_ enum __Step step)
{
    g_calls[step]++;
    return g_failAt == step ? g_failCode : USBTRANSFERCODE_SUCCESS;
}

// The 8-byte read before SET_ADDRESS. Only used below SuperSpeed.
enum USBTransferCode
UsbExecutePacket(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    (void)direction; (void)type; (void)valueLow; (void)index;
    CHECK(deviceContext->device_address == 0 && valueHigh == USB_DESCRIPTOR_DEVICE && length == 8);
    CHECK(g_speed < USBSPEED_SUPER);
    ((usb_device_descriptor_t*)buffer)->MaxPacketSize = 64;
    return __Answer(STEP_INITIAL_DESCRIPTOR);
}

enum USBTransferCode
UsbSetAddress(
    _In_ usb_device_context_t* deviceContext,
    _In_ int                   address)
{
    CHECK(address == 5 && deviceContext->device_address == 0);
    return __Answer(STEP_SET_ADDRESS);
}

enum USBTransferCode
UsbGetDeviceDescriptor(
    _In_ usb_device_context_t*    deviceContext,
    _In_ usb_device_descriptor_t* deviceDescriptor)
{
    CHECK(deviceContext->device_address == 5);
    memset(deviceDescriptor, 0, sizeof(*deviceDescriptor));
    deviceDescriptor->Class = USB_CLASS_INTERFACE;
    deviceDescriptor->VendorId = 0x0781;
    deviceDescriptor->ProductId = 0x5581;
    deviceDescriptor->StringIndexProduct = 2;
    deviceDescriptor->MaxPacketSize = g_speed >= USBSPEED_SUPER ? 9 : 64;
    return __Answer(STEP_DEVICE_DESCRIPTOR);
}

enum USBTransferCode
UsbGetStringDescriptor(
    _In_  usb_device_context_t* deviceContext,
    _In_  size_t                language,
    _In_  size_t                index,
    _Out_ mstring_t**           result)
{
    (void)deviceContext; (void)language;
    CHECK(index == 2);
    *result = NULL;
    return __Answer(STEP_STRING);
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(
    _In_ usb_device_context_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    static usb_device_interface_setting_t setting;
    static usb_device_interface_t         interface;

    (void)deviceContext;
    memset(configuration, 0, sizeof(*configuration));
    configuration->base.ConfigurationValue = 1;
    configuration->base.NumInterfaces = 1;
    setting.base.Class = USB_CLASS_MSD;
    interface.settings = &setting;
    interface.settings_count = 1;
    configuration->interfaces = &interface;
    return __Answer(STEP_CONFIGURATION);
}

void UsbFreeConfigDescriptor(_In_ usb_device_configuration_t* configuration) { (void)configuration; }

enum USBTransferCode
UsbSetConfiguration(
    _In_ usb_device_context_t* deviceContext,
    _In_ int                   configurationIndex)
{
    (void)deviceContext;
    CHECK(configurationIndex == 1);
    return __Answer(STEP_SET_CONFIGURATION);
}

uuid_t
DeviceRegister(
    _In_ Device_t*    device,
    _In_ unsigned int flags)
{
    (void)device; (void)flags;
    g_calls[STEP_REGISTRATION]++;
    return g_failAt == STEP_REGISTRATION ? UUID_INVALID : 100;
}

oserr_t
DeviceUnregister(
    _In_ uuid_t deviceId)
{
    CHECK(deviceId == 100);
    return OS_EOK;
}

// The device is removed from the controller also when it never got an
// address, so the controller can free its slot.
void
UsbDetachDevice(
    _In_ uuid_t                controllerId,
    _In_ usb_device_context_t* device)
{
    CHECK(controllerId == 10 && device->port_address == 3);
    g_detaches++;
}

void mstr_delete(_In_ mstring_t* string) { CHECK(string == NULL); }
char* mstr_u8(_In_ mstring_t* string) { (void)string; abort(); }

static oserr_t
__Enumerate(
    _In_ enum USBSpeed        speed,
    _In_ enum __Step          failAt,
    _In_ enum USBTransferCode failCode)
{
    Device_t        controllerDevice = { .Id = 10 };
    UsbController_t controller = { .Device = &controllerDevice, .DriverId = 73, .AddressMap = { 1 } };
    UsbHub_t        hub = { .DeviceId = 10, .DriverId = 73 };
    UsbPort_t       port = { .Address = 3 };
    oserr_t         oserr;

    g_speed = speed;
    g_failAt = failAt;
    g_failCode = failCode;
    memset(g_calls, 0, sizeof(g_calls));
    g_disables = g_detaches = g_errors = g_warnings = g_debugs = 0;
    g_errorLine[0] = g_debugLine[0] = 0;

    oserr = UsbCoreDevicesCreate(&controller, &hub, &port);
    CHECK(!controller.EnumerationRecovery.Pending);
    if (oserr == OS_EOK) {
        CHECK(port.Device != NULL && g_disables == 0 && g_errors == 0 && g_warnings == 0);
        CHECK(UsbCoreDevicesDestroy(&controller, &port) == OS_EOK);
    } else {
        // A clean port: disabled, device removed from the controller and usbd.
        CHECK(port.Device == NULL && port.Connected == 0 && port.Enabled == 0);
        CHECK(g_disables == 1 && g_detaches == 1);
        CHECK(g_errors == 1 && g_warnings == 0 && g_debugs == 0);
        CHECK(strncmp(g_errorLine, "[usb] [0:3] enumeration stopped at ", 35) == 0);
    }
    return oserr;
}

static void
__ExpectStop(
    _In_ enum USBSpeed        speed,
    _In_ enum __Step          step,
    _In_ enum USBTransferCode code,
    _In_ const char*          text)
{
    CHECK(__Enumerate(speed, step, code) != OS_EOK);
    if (strstr(g_errorLine, text) == NULL) {
        printf("step %u: \"%s\" does not contain \"%s\"\n", step, g_errorLine, text);
        exit(1);
    }

    // A request that ran out of time is not sent again.
    if (code == USBTRANSFERCODE_TIMEOUT) {
        CHECK(g_calls[step] == 1);
    }
}

int
main(void)
{
    // A SuperSpeed stick: one reset, SET_ADDRESS, descriptors, one debug line.
    CHECK(__Enumerate(USBSPEED_SUPER, STEP_NONE, USBTRANSFERCODE_SUCCESS) == OS_EOK);
    CHECK(g_calls[STEP_FIRST_RESET] == 1 && g_calls[STEP_SECOND_RESET] == 0);
    CHECK(g_calls[STEP_INITIAL_DESCRIPTOR] == 0 && g_calls[STEP_SET_ADDRESS] == 1);
    CHECK(g_debugs == 1);
    CHECK(strcmp(g_debugLine,
        "[usb] [0:3] super-speed device 0781:5581 class 08 at address 5, registered as device 100") == 0);

    // A high-speed device reads 8 bytes and is reset twice.
    CHECK(__Enumerate(USBSPEED_HIGH, STEP_NONE, USBTRANSFERCODE_SUCCESS) == OS_EOK);
    CHECK(g_calls[STEP_FIRST_RESET] == 1 && g_calls[STEP_SECOND_RESET] == 1);
    CHECK(g_calls[STEP_INITIAL_DESCRIPTOR] == 1 && g_debugs == 1);
    CHECK(strstr(g_debugLine, "high-speed device") != NULL);

    // Each step that never answers ends in one named error line.
    __ExpectStop(USBSPEED_SUPER, STEP_FIRST_RESET, USBTRANSFERCODE_SUCCESS,
        "first port reset: the reset did not finish in time");
    __ExpectStop(USBSPEED_HIGH, STEP_INITIAL_DESCRIPTOR, USBTRANSFERCODE_TIMEOUT,
        "8-byte device descriptor: no answer from the controller within 5 seconds");
    __ExpectStop(USBSPEED_HIGH, STEP_SECOND_RESET, USBTRANSFERCODE_SUCCESS,
        "second port reset: the reset did not finish in time");
    __ExpectStop(USBSPEED_SUPER, STEP_SET_ADDRESS, USBTRANSFERCODE_TIMEOUT,
        "SET_ADDRESS 5: no answer from the controller within 5 seconds");
    __ExpectStop(USBSPEED_SUPER, STEP_DEVICE_DESCRIPTOR, USBTRANSFERCODE_TIMEOUT,
        "device descriptor: no answer from the controller within 5 seconds");
    __ExpectStop(USBSPEED_SUPER, STEP_STRING, USBTRANSFERCODE_TIMEOUT,
        "string descriptor 2: no answer from the controller within 5 seconds");
    __ExpectStop(USBSPEED_SUPER, STEP_CONFIGURATION, USBTRANSFERCODE_TIMEOUT,
        "configuration descriptor: no answer from the controller within 5 seconds");
    __ExpectStop(USBSPEED_SUPER, STEP_SET_CONFIGURATION, USBTRANSFERCODE_TIMEOUT,
        "SET_CONFIGURATION 1: no answer from the controller within 5 seconds");
    __ExpectStop(USBSPEED_SUPER, STEP_REGISTRATION, USBTRANSFERCODE_SUCCESS,
        "driver registration");

    // A device error is tried once more where the step retries, and still
    // gives one line.
    __ExpectStop(USBSPEED_SUPER, STEP_SET_ADDRESS, USBTRANSFERCODE_STALL,
        "SET_ADDRESS 5: device stalled the request");
    CHECK(g_calls[STEP_SET_ADDRESS] == 2);
    __ExpectStop(USBSPEED_SUPER, STEP_DEVICE_DESCRIPTOR, USBTRANSFERCODE_NORESPONSE,
        "device descriptor: no response from the device");
    CHECK(g_calls[STEP_DEVICE_DESCRIPTOR] == 2);
    puts("usbd enumeration steps: one named error line per stopped step, no retry after a timeout, clean port, one debug line per device");
    return 0;
}
