/*
 * The firmware display stop request of the platform bus: the firmware kind
 * of a controller, the scaler rule, forwarding to the fake firmware driver of
 * platform_controller_test.inc, the error mapping, and the libddk wrapper.
 * The rules run on the synthetic tree, the forwarding on the Pi 4 and the
 * Compute Module 5 trees with their display overlay, where the scaler is
 * enabled and its clocks belong to the firmware clocks behind the mailbox.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/display.h>

// Display stop requests the fake firmware driver received.
static unsigned int g_fakeStopDisplays;
// Wire checks of the libddk wrapper, see __CheckStopWire.
static unsigned int g_stopWireChecks;

int
ctt_firmware_stop_display(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId)
{
    (void)client;
    (void)context;
    g_fakeStopDisplays++;
    return __FakeSend(deviceId);
}

int
ctt_firmware_stop_display_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

// What the libddk wrapper sends: the request number and one zero word.
static void
__CheckStopWire(enum OSIOCtlRequest request, void* buffer, size_t length)
{
    CHECK(request == OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE);
    CHECK(length == sizeof(uint32_t) && *(const uint32_t*)buffer == 0);
    g_stopWireChecks++;
}

static oserr_t
__StopRequest(struct PlatformEntry* entry, const void* buffer, size_t length)
{
    return DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE, (void*)buffer, length);
}

// The firmware kind on the synthetic tree: it needs a client node, and one
// device of the machine at a time has it. A device that is not a scaler may
// never ask, whatever its state.
static void
__DisplayStopSynthetic(struct PlatformBus* bus)
{
    struct PlatformEntry*     mailbox = __EntryNamed(bus, "mailbox@2000");
    struct PlatformEntry*     other = __EntryNamed(bus, "mailbox@2100");
    struct PlatformEntry*     device = __FindCompatible(bus, "test,device");
    struct FdtControllerNodes nodes;
    unsigned int              requests;

    memset(&g_fakeController, 0, sizeof(g_fakeController));
    memset(&g_manifest, 0, sizeof(g_manifest));
    g_fakeStopDisplays = 0;

    // Decoding: a device with a client node has the firmware behind it, a
    // device without one has not. No node is recorded.
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox->Firmware.FirmwareNode, DEVICE_CONTROLLER_FIRMWARE,
        NULL, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == FDT_CONTROLLER_NONE && nodes.ClockNode == FDT_CONTROLLER_NONE && nodes.RouteCount == 0);
    CHECK(FdtFindControllerNodes(bus->Tree, other->Firmware.FirmwareNode, DEVICE_CONTROLLER_FIRMWARE,
        NULL, &nodes) == OS_EOK);
    CHECK(FdtFindControllerNodes(bus->Tree, __Phandle(bus, 206), DEVICE_CONTROLLER_FIRMWARE,
        NULL, &nodes) == OS_ENOENT);

    // A device that is not a scaler is refused before anything else is
    // looked at, here before it is even prepared. Nothing is sent.
    requests = g_fakeController.Requests;
    CHECK(DeviceDisplayStopFirmware(device->DeviceId) == OS_ENOTSUPPORTED);
    CHECK(g_fakeController.Requests == requests && g_fakeStopDisplays == 0);

    // One device of the machine at a time serves firmware requests.
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    CHECK(__Stage(other, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    CHECK(mailbox->Consumer.Controller->Kinds == DEVICE_CONTROLLER_FIRMWARE);
    CHECK(DeviceControllerEnable(other->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EEXISTS);
    CHECK(other->Consumer.Controller == NULL);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EEXISTS);

    // Once the first device gives the kind up, the second one may take it.
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    CHECK(mailbox->Consumer.Controller == NULL);
    CHECK(DeviceControllerEnable(other->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    CHECK(DeviceControllerDisable(other->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);

    // An ended controller no longer serves firmware requests, so another
    // device may take the kind while the ended record still exists. The
    // record is kept here by a GPIO user.
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    __TestLock(bus);
    CHECK(DmGpioAddUser(__Phandle(bus, 203)) == OS_EOK);
    DmControllerEnd(&mailbox->Consumer);
    __TestUnlock(bus);
    CHECK(mailbox->Consumer.Controller != NULL && mailbox->Consumer.Controller->State == DmControllerEnded);
    CHECK(DeviceControllerEnable(other->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    CHECK(DeviceControllerDisable(other->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    __TestLock(bus);
    DmGpioRemoveUser(__Phandle(bus, 203));
    DmControllerCollect();
    __TestUnlock(bus);
    CHECK(mailbox->Consumer.Controller == NULL && DmControllerNext(NULL) == NULL);

    CHECK(__Stage(other, DeviceStop) == OS_EOK);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
    CHECK(g_fakeStopDisplays == 0);
}

// The request on a board tree. scalerCompatible names the board's scaler.
static void
__DisplayStopBoard(struct PlatformBus* bus, const char* scalerCompatible)
{
    struct PlatformEntry* scaler = __FindCompatible(bus, scalerCompatible);
    struct PlatformEntry* mailbox = __FindCompatible(bus, "brcm,bcm2835-mbox");
    struct timespec       start;
    unsigned int          requests;
    uint32_t              word = 0;

    CHECK(scaler != NULL && mailbox != NULL);
    memset(&g_fakeController, 0, sizeof(g_fakeController));
    memset(&g_manifest, 0, sizeof(g_manifest));
    g_fakeStopDisplays = 0;
    g_stopWireChecks = 0;

    // Only the device's driver, only after DevicePrepare. Nothing is sent.
    g_ioctlPrincipal = 2;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EBUSY);
    CHECK(g_fakeController.Requests == 0);

    // The scaler's clocks are firmware clocks. The mailbox driver enables
    // them, as the manifest of modules/platform/rpi-firmware/rpi-firmware.yaml
    // lets it, and the scaler then gets them at DevicePrepare.
    g_manifest.CompatibleCount = 2;
    strcpy(g_manifest.Compatibles[0], "raspberrypi,firmware-gpio");
    strcpy(g_manifest.Compatibles[1], "raspberrypi,firmware-clocks");
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    __ControllerJobsReset();
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(scaler->Binding == PlatformBindingAllowed);
    __ControllerJobsRun();
    CHECK(__Stage(scaler, DevicePrepare) == OS_EOK);
    CHECK(g_fakeController.Clocks[4] == 1);

    // Another process may not ask for a prepared scaler either.
    g_ioctlPrincipal = 2;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;

    // A prepared device that is not a scaler is refused.
    requests = g_fakeController.Requests;
    CHECK(DeviceDisplayStopFirmware(mailbox->DeviceId) == OS_ENOTSUPPORTED);

    // No driver serves firmware requests yet. That is an error of its own,
    // which no firmware answer gives. Nothing is sent.
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_ENOTCONNECTED);
    CHECK(g_fakeController.Requests == requests && g_fakeStopDisplays == 0);

    // The scaler has no client node, so it cannot serve firmware requests.
    CHECK(DeviceControllerEnable(scaler->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_ENOENT);

    // The mailbox driver serves firmware requests. The request reaches it
    // for the mailbox device, with the zero word of the wire format. It is
    // safe to repeat.
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    g_ioctlAnswer = __CheckStopWire;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EOK);
    CHECK(g_fakeStopDisplays == 1 && g_fakeController.LastDevice == mailbox->DeviceId);
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EOK);
    CHECK(g_fakeStopDisplays == 2 && g_stopWireChecks == 2);
    g_ioctlAnswer = NULL;

    // Broken arguments are refused before anything is sent.
    word = 1;
    CHECK(__StopRequest(scaler, &word, sizeof(word)) == OS_EINVALPARAMS);
    word = 0;
    CHECK(__StopRequest(scaler, &word, 2) == OS_EINVALPARAMS);
    CHECK(__StopRequest(scaler, NULL, 0) == OS_EINVALPARAMS);
    CHECK(g_fakeStopDisplays == 2);

    // The driver's answer is passed on. Its OS_ENOTSUPPORTED is a failed
    // request, since that code tells the caller that its device may not ask.
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EDEVFAULT);
    g_fakeController.Result = OS_EPROTOCOL;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EPROTOCOL);
    g_fakeController.Result = OS_ETIMEOUT;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_ETIMEOUT);
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EDEVFAULT);
    g_fakeController.Result = OS_EOK;
    CHECK(g_fakeStopDisplays == 6);

    // A driver that never answers fails the request at the deadline. The
    // request is abandoned and the driver keeps serving.
    g_fakeController.Mode = FakeControllerSilent;
    g_fakeController.Abandoned = 0;
    start = g_fakeNow;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_ETIMEOUT);
    CHECK(__FakeElapsedMs(&start) == DM_CONTROLLER_CALL_DEADLINE_MS);
    CHECK(g_fakeController.Abandoned == 1 && mailbox->Consumer.Controller->State == DmControllerWorking);
    g_fakeController.Mode = FakeControllerAnswers;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EOK);

    // A driver that has ended: the request that finds it gone fails, and
    // ends the controller. Later requests are not sent.
    g_fakeController.Mode = FakeControllerSendFails;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_ECONNABORTED);
    CHECK(mailbox->Consumer.Controller->State == DmControllerEnded);
    requests = g_fakeController.Requests;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_ENOTCONNECTED);
    CHECK(g_fakeController.Requests == requests);
    g_fakeController.Mode = FakeControllerAnswers;

    // The scaler stops without a request to the gone driver, which frees the
    // ended record.
    CHECK(__Stage(scaler, DeviceStop) == OS_EOK);
    CHECK(g_fakeController.Requests == requests && mailbox->Consumer.Controller == NULL);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
    memset(&g_manifest, 0, sizeof(g_manifest));
}
