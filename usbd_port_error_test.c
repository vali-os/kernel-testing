// Host test for usbd's handling of port events and of a port that its hub gave
// up (UsbCorePortEvent and UsbCorePortError in services/usbd/port_event.c).
//
// A device that was pulled and replaced before usbd handled the event is
// removed, and the new one is set up. An event for a device that is still
// there changes nothing.
//
// A hub driver reports a port error when the port can no longer be used: an
// over-current state, or the link of a SuperSpeed port that failed. The
// device on the port is removed. The port must then count as empty, so that
// the next port event with a device on it sets that device up. If the port
// kept its "connected" mark, the event would be taken for a status refresh
// and the device would never come back.
#include "../services/usbd/port_event.c"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_HUB        20
#define TEST_CONTROLLER 10

static UsbController_t     g_controller;
static UsbHub_t            g_hub;
static UsbPort_t           g_port;
static UsbPortDevice_t     g_device;
static USBPortDescriptor_t g_descriptor;
static int                 g_creates;
static int                 g_destroys;
static oserr_t             g_destroyStatus;
static bool                g_noPort;
static bool                g_replaced;
static int                 g_replacedChecks;

void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }

UsbHub_t*
UsbCoreHubsGet(
    _In_ uuid_t hubDeviceId)
{
    return hubDeviceId == TEST_HUB ? &g_hub : NULL;
}

UsbController_t*
UsbCoreControllerGet(
    _In_ uuid_t deviceId)
{
    return deviceId == TEST_CONTROLLER ? &g_controller : NULL;
}

UsbPort_t*
UsbCoreHubsGetPort(
    _In_ UsbHub_t* hub,
    _In_ uint8_t   portIndex)
{
    CHECK(hub == &g_hub && portIndex == 3);
    return g_noPort ? NULL : &g_port;
}

oserr_t
UsbHubQueryPort(
    _In_ uuid_t               hubDriverId,
    _In_ uuid_t               deviceId,
    _In_ uint8_t              portAddress,
    _In_ USBPortDescriptor_t* portDescriptor)
{
    (void)hubDriverId;
    CHECK(deviceId == TEST_HUB && portAddress == 3);
    *portDescriptor = g_descriptor;
    return OS_EOK;
}

oserr_t
UsbCoreDevicesCreate(
    _In_ UsbController_t* usbController,
    _In_ UsbHub_t*        usbHub,
    _In_ UsbPort_t*       usbPort)
{
    CHECK(usbController == &g_controller && usbHub == &g_hub && usbPort == &g_port);
    // A device is only set up on a port that has none.
    CHECK(usbPort->Device == NULL && usbPort->Connected == 0);
    g_creates++;
    usbPort->Device = &g_device;
    usbPort->Connected = 1;
    usbPort->Enabled = 1;
    return OS_EOK;
}

// Whether the device on the port is another one than the one that was set up.
bool
UsbCoreDevicesIsReplaced(
    _In_ UsbPort_t*                 port,
    _In_ const USBPortDescriptor_t* portDescriptor)
{
    CHECK(port == &g_port && port->Device == &g_device && portDescriptor->Connected == 1);
    g_replacedChecks++;
    return g_replaced;
}

oserr_t
UsbCoreDevicesDestroy(
    _In_ UsbController_t* controller,
    _In_ UsbPort_t*       port)
{
    CHECK(controller == &g_controller && port == &g_port && port->Device == &g_device);
    g_destroys++;
    if (g_destroyStatus == OS_EOK) {
        port->Device = NULL;
    }
    return g_destroyStatus;
}

int
main(void)
{
    g_hub.DeviceId = TEST_HUB;
    g_hub.ControllerDeviceId = TEST_CONTROLLER;

    // A device is plugged in and set up.
    g_descriptor = (USBPortDescriptor_t) { .Speed = USBSPEED_SUPER, .Enabled = 1, .Connected = 1 };
    UsbCorePortEvent(TEST_HUB, 3);
    CHECK(g_creates == 1 && g_port.Device == &g_device && g_port.Connected == 1);
    // The same state again with the same device is a refresh and sets nothing
    // up.
    UsbCorePortEvent(TEST_HUB, 3);
    CHECK(g_creates == 1 && g_destroys == 0 && g_replacedChecks == 1);

    // Pulled and plugged before the event: the port reads as connected again,
    // but the device is another one.
    g_replaced = true;
    UsbCorePortEvent(TEST_HUB, 3);
    CHECK(g_destroys == 1 && g_creates == 2 && g_port.Device == &g_device && g_port.Connected == 1);
    g_replaced = false;

    // A pull that is seen removes the device without that check.
    g_descriptor.Connected = g_descriptor.Enabled = 0;
    UsbCorePortEvent(TEST_HUB, 3);
    CHECK(g_destroys == 2 && g_creates == 2 && g_port.Connected == 0 && g_replacedChecks == 2);
    g_descriptor.Connected = g_descriptor.Enabled = 1;
    UsbCorePortEvent(TEST_HUB, 3);
    CHECK(g_creates == 3 && g_replacedChecks == 2);
    g_creates = 1;
    g_destroys = 0;

    // The hub gives the port up. The device is removed and the port counts
    // as empty.
    UsbCorePortError(TEST_HUB, 3);
    CHECK(g_destroys == 1 && g_port.Device == NULL && g_port.Connected == 0 && g_port.Enabled == 0);

    // The hub brought the port back with the device still on it. The event
    // sets the device up again.
    UsbCorePortEvent(TEST_HUB, 3);
    CHECK(g_creates == 2 && g_port.Device == &g_device && g_port.Connected == 1);

    // A port error for a port without a device clears the mark as well.
    g_port.Device = NULL;
    UsbCorePortError(TEST_HUB, 3);
    CHECK(g_destroys == 1 && g_port.Connected == 0 && g_port.Enabled == 0);

    // The removal of the device fails: the port still counts as empty, so
    // the next event is not taken for a refresh.
    g_port.Device = &g_device;
    g_port.Connected = 1;
    g_destroyStatus = OS_EUNKNOWN;
    UsbCorePortError(TEST_HUB, 3);
    CHECK(g_destroys == 2 && g_port.Connected == 0);
    g_destroyStatus = OS_EOK;
    g_port.Device = NULL;

    // A hub, a controller or a port that is not known changes nothing.
    g_port.Connected = 1;
    UsbCorePortError(TEST_HUB + 1, 3);
    CHECK(g_port.Connected == 1);
    g_hub.ControllerDeviceId = TEST_CONTROLLER + 1;
    UsbCorePortError(TEST_HUB, 3);
    CHECK(g_port.Connected == 1);
    g_hub.ControllerDeviceId = TEST_CONTROLLER;
    g_noPort = true;
    UsbCorePortError(TEST_HUB, 3);
    CHECK(g_port.Connected == 1 && g_destroys == 2);
    puts("usbd port events: a replaced device is removed and the new one set up passed");
    puts("usbd port error: the device is removed, the port counts as empty and the next port event sets a device up passed");
    return 0;
}
