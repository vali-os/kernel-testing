// Run the real usbd enumeration of one port against a fake hub and controller,
// and make each step fail in turn. Every failure must give exactly one error
// line that names the port, the step and the reason, leave the port disabled
// and the device removed, and must not try again after a request that ran out
// of time. A device that enumerates gives one debug line with its port, speed,
// vendor and product ID, class, address and device id.
//
// The last part gives the device several configurations and checks which one
// usbd reads, selects and passes on to the class driver.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "../services/usbd/devices.c"
#include "../services/usbd/configuration.c"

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
static char                 g_choiceLine[256];
static char                 g_warningLine[256];

// The removal of a device: what the controller driver and deviced answer,
// and the steps usbd took, one letter each. D is the detach, U the removal
// in deviced and A the release of the USB address.
static oserr_t              g_detachStatus = OS_EOK;
static oserr_t              g_unregisterStatus = OS_EOK;
static char                 g_removal[8];

// One configuration of the fake device, for the tests of the choice.
struct __TestConfiguration {
    uint8_t              Value;          // bConfigurationValue
    uint8_t              InterfaceCount;
    uint8_t              Class;          // Of the first interface
    uint8_t              Subclass;
    uint8_t              Protocol;
    enum USBTransferCode ReadResult;     // What a read by position answers
};

#define TEST_READS_MAX 16

// With g_configurationCount 0 the device descriptor reports no count and the
// device behaves as before: one mass storage configuration with value 1.
static const struct __TestConfiguration* g_configurations;
static uint8_t      g_configurationCount;
static uint8_t      g_deviceClass;
static unsigned int g_expectedWarnings;
static uint8_t      g_readPositions[TEST_READS_MAX];
static unsigned int g_readCount;
static uint8_t      g_activePosition;
static int          g_selectedValue;
static unsigned int g_registeredSubclass;
static uint8_t      g_registeredPosition;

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
        snprintf(g_warningLine, sizeof(g_warningLine), "%s", line);
    } else if (level == OSSYSLOGLEVEL_DEBUG) {
        // The line about the choice of a configuration comes before the
        // line of the registered device and is kept apart from it.
        if (strstr(line, " configurations, number ") != NULL) {
            snprintf(g_choiceLine, sizeof(g_choiceLine), "%s", line);
            return;
        }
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

// No device of this test is a hub with devices behind it. testing/usbd_subtree_test.c
// has those.
UsbHub_t* UsbCoreHubsGet(_In_ uuid_t hubDeviceId) { (void)hubDeviceId; return NULL; }
void UsbCoreHubsUnregister(_In_ uuid_t hubDeviceId) { (void)hubDeviceId; CHECK(false); }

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
    strcat(g_removal, "A");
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
    CHECK(g_speed < USBSPEED_SUPER);
    ((usb_device_descriptor_t*)buffer)->MaxPacketSize = 64;
    return __Answer(STEP_INITIAL_DESCRIPTOR);
}

enum USBTransferCode
UsbSetAddress(
    _In_ UsbDeviceContext_t* deviceContext,
    _In_ int                   address)
{
    CHECK(address == 5 && deviceContext->DeviceAddress == 0);
    return __Answer(STEP_SET_ADDRESS);
}

enum USBTransferCode
UsbGetDeviceDescriptor(
    _In_ UsbDeviceContext_t*    deviceContext,
    _In_ usb_device_descriptor_t* deviceDescriptor)
{
    CHECK(deviceContext->DeviceAddress == 5);
    memset(deviceDescriptor, 0, sizeof(*deviceDescriptor));
    deviceDescriptor->Class = g_deviceClass;
    deviceDescriptor->ConfigurationCount = g_configurationCount;
    deviceDescriptor->VendorId = 0x0781;
    deviceDescriptor->ProductId = 0x5581;
    deviceDescriptor->StringIndexProduct = 2;
    deviceDescriptor->MaxPacketSize = g_speed >= USBSPEED_SUPER ? 9 : 64;
    return __Answer(STEP_DEVICE_DESCRIPTOR);
}

enum USBTransferCode
UsbGetStringDescriptor(
    _In_  UsbDeviceContext_t* deviceContext,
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
    _In_ UsbDeviceContext_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    static usb_device_interface_setting_t setting;
    static usb_device_interface_t         interface;

    // The length of a configuration that the choice read must not be used
    // for the selected one.
    CHECK(deviceContext->ConfigurationLength == 0);
    g_activePosition = deviceContext->ConfigurationIndex;
    memset(configuration, 0, sizeof(*configuration));
    memset(&setting, 0, sizeof(setting));
    configuration->base.ConfigurationValue = 1;
    configuration->base.NumInterfaces = 1;
    setting.base.Class = USB_CLASS_MSD;
    if (g_configurationCount != 0) {
        const struct __TestConfiguration* source;

        CHECK(deviceContext->ConfigurationIndex < g_configurationCount);
        source = &g_configurations[deviceContext->ConfigurationIndex];
        configuration->base.ConfigurationValue = source->Value;
        configuration->base.NumInterfaces = source->InterfaceCount;
        setting.base.Class    = source->Class;
        setting.base.Subclass = source->Subclass;
        setting.base.Protocol = source->Protocol;
    }
    interface.settings = &setting;
    interface.settings_count = 1;
    configuration->interfaces = configuration->base.NumInterfaces != 0 ? &interface : NULL;
    return __Answer(STEP_CONFIGURATION);
}

// A read by position, which only the choice between configurations makes.
enum USBTransferCode
UsbGetConfigDescriptor(
    _In_ UsbDeviceContext_t*       deviceContext,
    _In_ int                         configurationIndex,
    _In_ usb_device_configuration_t* configuration)
{
    static usb_device_interface_setting_t setting;
    static usb_device_interface_t         interface;
    const struct __TestConfiguration*     source;

    CHECK(deviceContext->DeviceAddress == 5);
    CHECK(configurationIndex >= 0 && configurationIndex < g_configurationCount);
    CHECK(g_readCount < TEST_READS_MAX);
    g_readPositions[g_readCount++] = (uint8_t)configurationIndex;

    // A failed read leaves no interfaces behind, and its header is not valid.
    source = &g_configurations[configurationIndex];
    memset(configuration, 0, sizeof(*configuration));
    if (source->ReadResult != USBTRANSFERCODE_SUCCESS) {
        configuration->base.NumInterfaces = 1;
        return source->ReadResult;
    }

    // A real read stores the length when the position is the selected one,
    // which is position 0 during the choice. usbd must clear it before it
    // reads the configuration it picked.
    if (configurationIndex == deviceContext->ConfigurationIndex) {
        deviceContext->ConfigurationLength = 32;
    }
    memset(&setting, 0, sizeof(setting));
    configuration->base.ConfigurationValue = source->Value;
    configuration->base.NumInterfaces = source->InterfaceCount;
    setting.base.Class    = source->Class;
    setting.base.Subclass = source->Subclass;
    setting.base.Protocol = source->Protocol;
    interface.settings = &setting;
    interface.settings_count = 1;
    configuration->interfaces = source->InterfaceCount != 0 ? &interface : NULL;
    return USBTRANSFERCODE_SUCCESS;
}

void UsbFreeConfigDescriptor(_In_ usb_device_configuration_t* configuration) { (void)configuration; }

enum USBTransferCode
UsbSetConfiguration(
    _In_ UsbDeviceContext_t* deviceContext,
    _In_ int                   configurationIndex)
{
    (void)deviceContext;
    g_selectedValue = configurationIndex;
    return __Answer(STEP_SET_CONFIGURATION);
}

oserr_t
DeviceRegister(
    _InOut_   Device_t*    device,
    _In_      unsigned int flags,
    _Out_Opt_ uuid_t*      deviceIdOut)
{
    (void)flags;
    g_calls[STEP_REGISTRATION]++;
    // The class driver gets the class in the subclass field and the position
    // of the selected configuration in the device context.
    g_registeredSubclass = device->Subclass;
    g_registeredPosition = ((UsbDevice_t*)device)->DeviceContext.ConfigurationIndex;
    if (g_failAt == STEP_REGISTRATION) {
        return OS_EUNKNOWN;
    }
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
    CHECK(deviceId == 100);
    // Only a completed detach proves that the controller let go.
    CHECK(flags == (g_detachStatus == OS_EOK ? DEVICE_UNREGISTER_FLAG_DMA_ENDED : 0U));
    strcat(g_removal, "U");
    return g_unregisterStatus;
}

// The device is removed from the controller also when it never got an
// address, so the controller can free its slot.
oserr_t
UsbDetachDevice(
    _In_ uuid_t                controllerId,
    _In_ UsbDeviceContext_t* device)
{
    CHECK(controllerId == 10 && device->PortAddress == 3);
    g_detaches++;
    strcat(g_removal, "D");
    return g_detachStatus;
}

void mstr_delete(_In_ mstring_t* string) { CHECK(string == NULL); }
char* mstr_u8(_In_ mstring_t* string) { (void)string; abort(); }

// Removes a device that was set up, and keeps what the enumeration logged.
// The device is detached first, then removed from deviced. Its address is
// freed last, and only when the controller driver and deviced both answer OS_EOK.
static void
__CheckRemoval(
    _In_ UsbController_t* controller,
    _In_ UsbPort_t*       port)
{
    char         line[256];
    char         expected[256];
    unsigned int debugs = g_debugs;
    unsigned int warnings = g_warnings;

    snprintf(line, sizeof(line), "%s", g_debugLine);
    snprintf(expected, sizeof(expected),
             "[usb] [0:3] device 100 at address 5 removed, detach status %u, deviced status %u",
             g_detachStatus, g_unregisterStatus);
    CHECK(UsbCoreDevicesDestroy(controller, port) == OS_EOK);
    CHECK(port->Device == NULL);
    if (g_unregisterStatus == OS_EOK && g_detachStatus != OS_EOK) {
        // The driver let go, but the controller may still use the address.
        CHECK(g_debugs == debugs + 2);
        CHECK(strcmp(g_debugLine,
              "[usb] [0:3] the detach of device 100 proved nothing, address 5 stays reserved") == 0);
    } else {
        CHECK(g_debugs == debugs + 1 && strcmp(g_debugLine, expected) == 0);
    }
    CHECK(strcmp(g_removal, g_unregisterStatus == OS_EOK && g_detachStatus == OS_EOK ? "DUA" : "DU") == 0);
    // A driver that cannot let go of a device yet is expected and is no
    // warning.
    CHECK(g_warnings == warnings +
          (g_unregisterStatus != OS_EOK && g_unregisterStatus != OS_ENOTSUPPORTED ? 1 : 0));
    g_debugs = debugs;
    g_warnings = warnings;
    snprintf(g_debugLine, sizeof(g_debugLine), "%s", line);
}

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
    g_errorLine[0] = g_debugLine[0] = g_choiceLine[0] = g_warningLine[0] = 0;
    g_readCount = 0;
    g_activePosition = 0xFF;
    g_selectedValue = -1;
    g_removal[0] = 0;

    oserr = UsbCoreDevicesCreate(&controller, &hub, &port);
    CHECK(!controller.EnumerationRecovery.Pending);
    if (oserr == OS_EOK) {
        CHECK(port.Device != NULL && g_disables == 0 && g_errors == 0);
        CHECK(g_warnings == g_expectedWarnings);
        // The descriptor is kept, to tell the device from another one later.
        CHECK(port.Device->Descriptor.VendorId == 0x0781 && port.Device->Descriptor.ProductId == 0x5581);
        __CheckRemoval(&controller, &port);
    } else {
        // A clean port: disabled, device removed from the controller and usbd.
        CHECK(port.Device == NULL && port.Connected == 0 && port.Enabled == 0);
        CHECK(g_disables == 1 && g_detaches == 1);
        // No driver ever knew the device. An address that was reserved for it
        // is freed after the detach, once.
        CHECK(strcmp(g_removal, failAt >= STEP_SET_ADDRESS ? "DA" : "D") == 0);
        CHECK(g_errors == 1 && g_warnings == g_expectedWarnings && g_debugs == 0);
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

// Enumerates a device with the given configurations and checks which
// positions were read for the choice, which position was read as the selected
// one, which value went into SET_CONFIGURATION and what the class driver got.
static void
__ExpectChoice(
    _In_ uint8_t                           deviceClass,
    _In_ const struct __TestConfiguration* configurations,
    _In_ uint8_t                           count,
    _In_ unsigned int                      expectedReads,
    _In_ unsigned int                      expectedWarnings,
    _In_ uint8_t                           expectedPosition)
{
    unsigned int i;

    g_deviceClass        = deviceClass;
    g_configurations     = configurations;
    g_configurationCount = count;
    g_expectedWarnings   = expectedWarnings;
    CHECK(__Enumerate(USBSPEED_HIGH, STEP_NONE, USBTRANSFERCODE_SUCCESS) == OS_EOK);

    // The positions are read once each, in order.
    CHECK(g_readCount == expectedReads);
    for (i = 0; i < g_readCount; i++) {
        CHECK(g_readPositions[i] == i);
    }
    CHECK(g_activePosition == expectedPosition && g_registeredPosition == expectedPosition);
    CHECK(g_selectedValue == configurations[expectedPosition].Value);
    CHECK(g_calls[STEP_CONFIGURATION] == 1 && g_calls[STEP_SET_CONFIGURATION] == 1);

    g_deviceClass        = USB_CLASS_INTERFACE;
    g_configurations     = NULL;
    g_configurationCount = 0;
    g_expectedWarnings   = 0;
}

static void
__TestConfigurationChoice(void)
{
    // QEMU's usb-net: communications device class, RNDIS first with value 2,
    // CDC-ECM second with value 1.
    static const struct __TestConfiguration usbNet[] = {
        { 2, 1, USB_CLASS_CDC, 0x02, 0xFF, USBTRANSFERCODE_SUCCESS },
        { 1, 2, USB_CLASS_CDC, 0x06, 0x00, USBTRANSFERCODE_SUCCESS }
    };
    // A Realtek RTL8153: device class 0, vendor mode first, CDC-ECM second.
    static const struct __TestConfiguration realtek[] = {
        { 1, 1, USB_CLASS_VENDOR_SPEC, 0xFF, 0x00, USBTRANSFERCODE_SUCCESS },
        { 2, 2, USB_CLASS_CDC, 0x06, 0x00, USBTRANSFERCODE_SUCCESS }
    };
    // The second configuration cannot be read.
    static const struct __TestConfiguration unreadable[] = {
        { 1, 1, USB_CLASS_MSD, 0x06, 0x50, USBTRANSFERCODE_SUCCESS },
        { 2, 1, USB_CLASS_HID, 0x00, 0x00, USBTRANSFERCODE_STALL }
    };
    // The first configuration has no interfaces.
    static const struct __TestConfiguration emptyFirst[] = {
        { 1, 0, 0, 0, 0, USBTRANSFERCODE_SUCCESS },
        { 2, 1, USB_CLASS_HID, 0x01, 0x01, USBTRANSFERCODE_SUCCESS }
    };
    // The only configuration has no interfaces.
    static const struct __TestConfiguration emptyOnly[] = {
        { 1, 0, 0, 0, 0, USBTRANSFERCODE_SUCCESS }
    };
    // No configuration can be read by position.
    static const struct __TestConfiguration noneReadable[] = {
        { 1, 1, USB_CLASS_MSD, 0x06, 0x50, USBTRANSFERCODE_STALL },
        { 2, 1, USB_CLASS_HID, 0x00, 0x00, USBTRANSFERCODE_STALL }
    };
    static struct __TestConfiguration many[12];
    unsigned int                      i;

    // One configuration: no read by position, position 0, no choice line.
    static const struct __TestConfiguration single[] = {
        { 1, 1, USB_CLASS_CDC, 0x02, 0xFF, USBTRANSFERCODE_SUCCESS }
    };
    __ExpectChoice(USB_CLASS_CDC, single, 1, 0, 0, 0);
    CHECK(g_choiceLine[0] == 0);

    __ExpectChoice(USB_CLASS_CDC, usbNet, 2, 2, 0, 1);
    CHECK(strcmp(g_choiceLine,
        "[usb] [0:3] device 0781:5581 has 2 configurations, number 1 is selected") == 0);
    // The class driver is matched on class 0x02 in the upper half.
    CHECK(g_registeredSubclass == 0x20000);
    CHECK(strstr(g_debugLine, "class 02 at address 5") != NULL);

    // Device class 0 takes the class of the first interface of the selected
    // configuration, not of the first configuration.
    __ExpectChoice(USB_CLASS_INTERFACE, realtek, 2, 2, 0, 1);
    CHECK(g_registeredSubclass == 0x20000);

    // A configuration that cannot be read is left out with one warning.
    __ExpectChoice(USB_CLASS_INTERFACE, unreadable, 2, 2, 1, 0);
    CHECK(strcmp(g_warningLine,
        "[usb] [0:3] configuration 1 of 2 could not be read and is left out: device stalled the request") == 0);
    CHECK(g_registeredSubclass == 0x80000);
    __ExpectChoice(USB_CLASS_INTERFACE, noneReadable, 2, 2, 2, 0);

    // A configuration without interfaces has no first interface to look at.
    __ExpectChoice(USB_CLASS_INTERFACE, emptyFirst, 2, 2, 0, 1);
    CHECK(g_registeredSubclass == 0x30000);
    __ExpectChoice(USB_CLASS_INTERFACE, emptyOnly, 1, 0, 0, 0);
    CHECK(g_registeredSubclass == 0);

    // Twelve vendor configurations: eight are read, the first is selected.
    for (i = 0; i < 12; i++) {
        many[i] = (struct __TestConfiguration) {
            (uint8_t)(i + 1), 1, USB_CLASS_VENDOR_SPEC, 0, 0, USBTRANSFERCODE_SUCCESS };
    }
    __ExpectChoice(USB_CLASS_INTERFACE, many, 12, 8, 0, 0);

    // The selected configuration cannot be read as the active one: one error
    // line of the configuration step, and the warning stays out of it.
    g_deviceClass = USB_CLASS_CDC; g_configurations = usbNet; g_configurationCount = 2;
    __ExpectStop(USBSPEED_HIGH, STEP_CONFIGURATION, USBTRANSFERCODE_TIMEOUT,
        "configuration descriptor: no answer from the controller within 5 seconds");
    CHECK(g_readCount == 2 && g_activePosition == 1);
    g_deviceClass = USB_CLASS_INTERFACE; g_configurations = NULL; g_configurationCount = 0;
}

// The rule itself, without any request.
static void
__TestConfigurationRule(void)
{
    static const UsbConfigurationSummary_t rndis     = { 0, 1, USB_CLASS_CDC, 0x02, 0xFF };
    static const UsbConfigurationSummary_t rndisAt1  = { 1, 1, USB_CLASS_CDC, 0x02, 0xFF };
    static const UsbConfigurationSummary_t sync      = { 0, 1, USB_CLASS_MISC, 0x01, 0x01 };
    static const UsbConfigurationSummary_t modem     = { 0, 2, USB_CLASS_CDC, 0x02, 0x01 };
    UsbConfigurationSummary_t              list[3];

    // RNDIS first is passed over for ECM, and for a vendor configuration too.
    list[0] = rndis;
    list[1] = (UsbConfigurationSummary_t) { 1, 2, USB_CLASS_CDC, 0x06, 0x00 };
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_CDC, list, 2) == 1);
    list[1] = (UsbConfigurationSummary_t) { 1, 1, USB_CLASS_VENDOR_SPEC, 0x00, 0x00 };
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_CDC, list, 2) == 1);

    // RNDIS as the only configuration that could be read is taken.
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_CDC, list, 1) == 0);
    // Only the first configuration of the device is passed over. RNDIS at
    // position 1 counts as an ordinary class configuration.
    list[0] = (UsbConfigurationSummary_t) { 0, 1, USB_CLASS_VENDOR_SPEC, 0x00, 0x00 };
    list[1] = rndisAt1;
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, list, 2) == 1);
    // The answer is the position in the device, not in the list.
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, &list[1], 1) == 1);

    // ActiveSync first is passed over like RNDIS.
    list[0] = sync;
    list[1] = (UsbConfigurationSummary_t) { 1, 1, USB_CLASS_MSD, 0x06, 0x50 };
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_MISC, list, 2) == 1);

    // A serial modem has the class and subclass of RNDIS and another
    // protocol. It is not passed over.
    list[0] = modem;
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_CDC, list, 2) == 0);

    // Vendor, NCM, ECM: the first class configuration wins, not the last.
    list[0] = (UsbConfigurationSummary_t) { 0, 1, USB_CLASS_VENDOR_SPEC, 0xFF, 0x00 };
    list[1] = (UsbConfigurationSummary_t) { 1, 2, USB_CLASS_CDC, 0x0D, 0x00 };
    list[2] = (UsbConfigurationSummary_t) { 2, 2, USB_CLASS_CDC, 0x06, 0x00 };
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, list, 3) == 1);

    // A vendor specific device class keeps the first configuration, whatever
    // its interfaces say.
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_VENDOR_SPEC, list, 3) == 0);

    // All vendor specific: the first one.
    list[1] = (UsbConfigurationSummary_t) { 1, 1, USB_CLASS_VENDOR_SPEC, 0x00, 0x00 };
    list[2] = (UsbConfigurationSummary_t) { 2, 1, USB_CLASS_VENDOR_SPEC, 0x00, 0x00 };
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, list, 3) == 0);

    // A configuration without interfaces is only taken when nothing else is
    // there. Its class fields are 0 and mean nothing.
    list[0] = (UsbConfigurationSummary_t) { 0, 0, 0, 0, 0 };
    list[1] = (UsbConfigurationSummary_t) { 1, 1, USB_CLASS_HID, 0x01, 0x01 };
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, list, 2) == 1);
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, list, 1) == 0);

    // Nothing could be read.
    CHECK(UsbCoreChooseConfiguration(USB_CLASS_INTERFACE, list, 0) == 0);
}

// A device is removed with each answer of the controller driver and deviced.
static void
__TestRemoval(void)
{
    static const oserr_t answers[] = { OS_EOK, OS_ENOTSUPPORTED, OS_ETIMEOUT, OS_EBUSY };

    for (size_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
        for (size_t j = 0; j < sizeof(answers) / sizeof(answers[0]); j++) {
            g_detachStatus = answers[i];
            g_unregisterStatus = answers[j];
            CHECK(__Enumerate(USBSPEED_SUPER, STEP_NONE, USBTRANSFERCODE_SUCCESS) == OS_EOK);
        }
    }
    g_detachStatus = g_unregisterStatus = OS_EOK;
    puts("usbd removal: detach, deviced, address, the flag, and the address kept unless both answer OS_EOK passed");
}

// A port that was connected and is connected now. The device was replaced
// when the port lost its enable, when the device does not answer at its old
// address, or when its descriptor is another one.
static void
__TestReplacedDevice(void)
{
    UsbPortDevice_t     device = { .Base = { .DeviceAddress = 5, .PortAddress = 3 } };
    UsbPort_t           port = { .Address = 3, .Connected = 1, .Enabled = 1, .Device = &device };
    USBPortDescriptor_t status = { .Connected = 1, .Enabled = 1, .Speed = USBSPEED_SUPER };

    g_failAt = STEP_NONE;
    memset(g_calls, 0, sizeof(g_calls));
    CHECK(UsbGetDeviceDescriptor(&device.Base, &device.Descriptor) == USBTRANSFERCODE_SUCCESS);
    CHECK(!UsbCoreDevicesIsReplaced(&port, &status) && g_calls[STEP_DEVICE_DESCRIPTOR] == 2);

    device.Descriptor.DeviceReleaseNumberBCD = 0x0100;
    CHECK(UsbCoreDevicesIsReplaced(&port, &status) && g_calls[STEP_DEVICE_DESCRIPTOR] == 3);
    device.Descriptor.DeviceReleaseNumberBCD = 0;

    g_failAt = STEP_DEVICE_DESCRIPTOR;
    g_failCode = USBTRANSFERCODE_NORESPONSE;
    CHECK(UsbCoreDevicesIsReplaced(&port, &status) && g_calls[STEP_DEVICE_DESCRIPTOR] == 4);
    g_failAt = STEP_NONE;

    // A port that is not enabled needs no request.
    status.Enabled = 0;
    CHECK(UsbCoreDevicesIsReplaced(&port, &status) && g_calls[STEP_DEVICE_DESCRIPTOR] == 4);
    puts("usbd replaced device: a lost enable, no answer or another descriptor passed");
}

int
main(void)
{
    g_deviceClass = USB_CLASS_INTERFACE;

    // A SuperSpeed stick: one reset, SET_ADDRESS, descriptors, one debug line.
    CHECK(__Enumerate(USBSPEED_SUPER, STEP_NONE, USBTRANSFERCODE_SUCCESS) == OS_EOK);
    CHECK(g_calls[STEP_FIRST_RESET] == 1 && g_calls[STEP_SECOND_RESET] == 0);
    CHECK(g_calls[STEP_INITIAL_DESCRIPTOR] == 0 && g_calls[STEP_SET_ADDRESS] == 1);
    CHECK(g_debugs == 1 && g_readCount == 0 && g_activePosition == 0 && g_selectedValue == 1);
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

    __TestRemoval();
    __TestReplacedDevice();
    __TestConfigurationRule();
    __TestConfigurationChoice();
    puts("usbd configuration choice: RNDIS and vendor modes passed over, position and value kept apart, "
         "unreadable configurations left out, at most eight read");
    return 0;
}
