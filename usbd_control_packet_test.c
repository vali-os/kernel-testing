// Run the real usbd enumeration of one port against a fake hub and controller.
// The fake controller refuses an address step whose control packet size does
// not fit the port speed, as a real xHCI controller refuses Address Device.
// A SuperSpeed device reports bMaxPacketSize0 as an exponent (9 means 512).
// SuperSpeed devices get no 8-byte read and no second reset before the
// address step, like Linux enumerates them, so their value is checked in the
// full descriptor after SET_ADDRESS.
#include <stdio.h>
#include <stdlib.h>
#include "../services/usbd/devices.c"
#include "../services/usbd/configuration.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static enum USBSpeed g_speed;
static uint8_t       g_initialValue;
static uint8_t       g_fullValue;
static uint16_t      g_addressPacketSize;
static unsigned int  g_addressSteps;
static unsigned int  g_initialReads;
static unsigned int  g_resets;
static unsigned int  g_fullDescriptors;
static unsigned int  g_registered;
static unsigned int  g_disables;
static unsigned int  g_errors;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    (void)format;
}

static int g_errno;

int*
__errno(void)
{
    return &g_errno;
}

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

int
usched_job_sleep(
    _In_ const struct timespec* until)
{
    (void)until;
    return 0;
}

oserr_t
UsbHubResetPort(
    _In_ uuid_t               hubDriverId,
    _In_ uuid_t               deviceId,
    _In_ uint8_t              portAddress,
    _In_ USBPortDescriptor_t* portDescriptor)
{
    CHECK(hubDriverId == 73 && deviceId == 10 && portAddress == 3);
    g_resets++;
    *portDescriptor = (USBPortDescriptor_t) { .Speed = g_speed, .Enabled = 1, .Connected = 1 };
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
    *address = 1;
    return OS_EOK;
}

// The device of this test is no hub.
UsbHub_t* UsbCoreHubsGet(_In_ uuid_t hubDeviceId) { (void)hubDeviceId; return NULL; }
void UsbCoreHubsUnregister(_In_ uuid_t hubDeviceId) { (void)hubDeviceId; CHECK(false); }

void
UsbCoreControllerReleaseAddress(
    _In_ UsbController_t* controller,
    _In_ int              address)
{
    (void)controller;
    CHECK(address == 1);
}

// The first 8 bytes of the device descriptor, read at address zero.
enum USBTransferCode
UsbExecutePacket(
    _In_ UsbDeviceContext_t* deviceContext,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    (void)direction; (void)type; (void)valueLow; (void)index;
    CHECK(deviceContext->DeviceAddress == 0 && valueHigh == USB_DESCRIPTOR_DEVICE && length == 8);
    CHECK(g_speed < USBSPEED_SUPER && deviceContext->DeviceMps == 64);
    g_initialReads++;
    ((usb_device_descriptor_t*)buffer)->MaxPacketSize = g_initialValue;
    return USBTRANSFERCODE_SUCCESS;
}

// A real controller puts the control packet size into the endpoint context of
// Address Device and refuses a size that does not fit the speed.
enum USBTransferCode
UsbSetAddress(
    _In_ UsbDeviceContext_t* deviceContext,
    _In_ int                   address)
{
    uint16_t size = deviceContext->DeviceMps;

    CHECK(address == 1);
    g_addressSteps++;
    g_addressPacketSize = size;
    if (deviceContext->Speed >= USBSPEED_SUPER) {
        if (size != 512) {
            return USBTRANSFERCODE_INVALID;
        }
    } else if (size != 8 && size != 16 && size != 32 && size != 64) {
        return USBTRANSFERCODE_INVALID;
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetDeviceDescriptor(
    _In_ UsbDeviceContext_t*    deviceContext,
    _In_ usb_device_descriptor_t* deviceDescriptor)
{
    CHECK(deviceContext->DeviceAddress == 1);
    g_fullDescriptors++;
    memset(deviceDescriptor, 0, sizeof(*deviceDescriptor));
    deviceDescriptor->Class = USB_CLASS_MSD;
    deviceDescriptor->MaxPacketSize = g_fullValue;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetStringDescriptor(
    _In_  UsbDeviceContext_t* deviceContext,
    _In_  size_t                language,
    _In_  size_t                index,
    _Out_ mstring_t**           result)
{
    // The fake device has no string indexes, so no string is requested.
    (void)deviceContext; (void)language; (void)index; (void)result;
    CHECK(false);
    return USBTRANSFERCODE_STALL;
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(
    _In_ UsbDeviceContext_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    (void)deviceContext;
    memset(configuration, 0, sizeof(*configuration));
    configuration->base.ConfigurationValue = 1;
    return USBTRANSFERCODE_SUCCESS;
}

// The fake device has one configuration, so usbd has no choice to make and
// reads no configuration by its position.
enum USBTransferCode
UsbGetConfigDescriptor(
    _In_ UsbDeviceContext_t*       deviceContext,
    _In_ int                         configurationIndex,
    _In_ usb_device_configuration_t* configuration)
{
    (void)deviceContext; (void)configurationIndex; (void)configuration;
    CHECK(false);
    return USBTRANSFERCODE_STALL;
}

void
UsbFreeConfigDescriptor(
    _In_ usb_device_configuration_t* configuration)
{
    (void)configuration;
}

enum USBTransferCode
UsbSetConfiguration(
    _In_ UsbDeviceContext_t* deviceContext,
    _In_ int                   configurationIndex)
{
    (void)deviceContext;
    CHECK(configurationIndex == 1);
    return USBTRANSFERCODE_SUCCESS;
}

oserr_t
DeviceRegister(
    _InOut_   Device_t*    device,
    _In_      unsigned int flags,
    _Out_Opt_ uuid_t*      deviceIdOut)
{
    (void)flags;
    g_registered++;
    device->Id = 100;
    if (deviceIdOut != NULL) {
        *deviceIdOut = 100;
    }
    return OS_EOK;
}

oserr_t
DeviceUnregister(
    _In_ uuid_t       deviceId,
    _In_ unsigned int flags)
{
    CHECK(deviceId == 100 && (flags & ~DEVICE_UNREGISTER_FLAG_DMA_ENDED) == 0);
    return OS_EOK;
}

oserr_t
UsbDetachDevice(
    _In_ uuid_t                controllerId,
    _In_ UsbDeviceContext_t* device)
{
    (void)device;
    CHECK(controllerId == 10);
    return OS_EOK;
}

void
mstr_delete(
    _In_ mstring_t* string)
{
    CHECK(string == NULL);
}

char*
mstr_u8(
    _In_ mstring_t* string)
{
    (void)string;
    abort();
}

// Enumerates one device on root port 3 and returns the result of
// UsbCoreDevicesCreate. The device is removed again before returning.
static oserr_t
__Enumerate(
    _In_ enum USBSpeed speed,
    _In_ uint8_t       initialValue,
    _In_ uint8_t       fullValue)
{
    Device_t        controllerDevice = { .Id = 10 };
    UsbController_t controller = { .Device = &controllerDevice, .DriverId = 73, .AddressMap = { 1 } };
    UsbHub_t        hub = { .DeviceId = 10, .DriverId = 73 };
    UsbPort_t       port = { .Address = 3 };
    oserr_t         oserr;

    g_speed = speed;
    g_initialValue = initialValue;
    g_fullValue = fullValue;
    g_addressPacketSize = 0;
    g_addressSteps = g_fullDescriptors = g_registered = g_disables = g_errors = 0;
    g_initialReads = g_resets = 0;

    oserr = UsbCoreDevicesCreate(&controller, &hub, &port);
    CHECK(!controller.EnumerationRecovery.Pending);
    if (oserr == OS_EOK) {
        CHECK(port.Device != NULL && g_registered == 1 && g_disables == 0);
        CHECK(UsbCoreDevicesDestroy(&controller, &port) == OS_EOK);
    } else {
        CHECK(port.Device == NULL && g_registered == 0 && g_disables == 1);
    }
    return oserr;
}

int
main(void)
{
    // SuperSpeed and SuperSpeedPlus: one reset, then SET_ADDRESS with 512
    // bytes before any descriptor is read. 9 means 2^9 = 512 bytes.
    CHECK(__Enumerate(USBSPEED_SUPER, 9, 9) == OS_EOK);
    CHECK(g_addressSteps == 1 && g_addressPacketSize == 512 && g_fullDescriptors == 1);
    CHECK(g_resets == 1 && g_initialReads == 0);
    CHECK(__Enumerate(USBSPEED_SUPER_PLUS, 9, 9) == OS_EOK);
    CHECK(g_addressPacketSize == 512 && g_resets == 1 && g_initialReads == 0);

    // Any other SuperSpeed value in the full descriptor is refused, with one
    // error line from the step.
    CHECK(__Enumerate(USBSPEED_SUPER, 9, 64) != OS_EOK);
    CHECK(g_addressSteps == 1 && g_fullDescriptors == 1 && g_errors == 1);
    CHECK(__Enumerate(USBSPEED_SUPER, 9, 10) != OS_EOK);
    CHECK(g_errors == 1);
    CHECK(__Enumerate(USBSPEED_SUPER, 9, 0) != OS_EOK);
    CHECK(g_errors == 1);
    CHECK(__Enumerate(USBSPEED_SUPER, 9, 8) != OS_EOK);
    CHECK(g_addressSteps == 1 && g_fullDescriptors == 1 && g_errors == 1);

    // High and full speed keep the value in bytes, and read 8 bytes and reset
    // a second time before SET_ADDRESS.
    CHECK(__Enumerate(USBSPEED_HIGH, 64, 64) == OS_EOK);
    CHECK(g_addressPacketSize == 64 && g_resets == 2 && g_initialReads == 1);
    CHECK(__Enumerate(USBSPEED_FULL, 8, 8) == OS_EOK);
    CHECK(g_addressPacketSize == 8);
    CHECK(__Enumerate(USBSPEED_FULL, 16, 16) == OS_EOK);
    CHECK(g_addressPacketSize == 16);
    CHECK(__Enumerate(USBSPEED_FULL, 32, 32) == OS_EOK);
    CHECK(g_addressPacketSize == 32);

    // Sizes outside 8, 16, 32 and 64 are refused before the address step.
    CHECK(__Enumerate(USBSPEED_FULL, 9, 9) != OS_EOK);
    CHECK(g_addressSteps == 0 && g_errors == 1);
    CHECK(__Enumerate(USBSPEED_HIGH, 0, 0) != OS_EOK);
    CHECK(g_addressSteps == 0);
    CHECK(__Enumerate(USBSPEED_HIGH, 128, 128) != OS_EOK);
    CHECK(g_addressSteps == 0);
    puts("USB control packet size: SuperSpeed addressed after one reset with 512 and exponent 9 checked, invalid low/full/high values refused before SET_ADDRESS");
    return 0;
}
