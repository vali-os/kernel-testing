/*
 * The firmware display stop request of the platform bus: the firmware kind
 * of a controller, the scaler rule, forwarding to the fake firmware driver of
 * platform_controller_test.inc, the error mapping, and the libddk wrapper.
 * The rules run on the synthetic tree, the forwarding on the Pi 4 and the
 * Compute Module 5 trees with their display overlay, where the scaler is
 * enabled and its clocks belong to the firmware clocks behind the mailbox.
 */

#include <ddk/devices/clock.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/display_firmware.h>

// Display stop requests the fake firmware driver received.
static unsigned int g_fakeStopDisplays;
// Wire checks of the libddk wrapper, see __CheckStopWire.
static unsigned int g_stopWireChecks;
// The last log line, defined in platform_bus_test.c.
static char         g_logLast[256];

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
    uint64_t              hz;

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
    CHECK(scaler->Consumer.Binding == DmConsumerBindingAllowed);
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

    // A firmware with a picture up can take long to answer the stop. The
    // driver answers after 3 seconds, the whole time the Raspberry Pi
    // firmware driver gives the firmware, and far past the 100 ms of every
    // other request. deviced still waits for the answer and passes it on.
    g_fakeController.Mode = FakeControllerAnswersLate;
    g_fakeController.Abandoned = 0;
    start = g_fakeNow;
    g_fakeController.AnswerAt = g_fakeNow;
    g_fakeController.AnswerAt.tv_sec += 3;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_EOK);
    CHECK(__FakeElapsedMs(&start) == 3000);
    CHECK(g_fakeController.Abandoned == 0 && g_fakeStopDisplays == 7);

    // A driver that never answers fails the request at the deadline of the
    // display stop, not before. The request is abandoned and the driver
    // keeps serving.
    g_fakeController.Mode = FakeControllerSilent;
    start = g_fakeNow;
    CHECK(DeviceDisplayStopFirmware(scaler->DeviceId) == OS_ETIMEOUT);
    CHECK(__FakeElapsedMs(&start) == DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS);
    CHECK(g_fakeController.Abandoned == 1 && mailbox->Consumer.Controller->State == DmControllerWorking);

    // The longer deadline is for the display stop only. A clock rate read
    // the driver does not answer still ends after 100 ms.
    start = g_fakeNow;
    CHECK(DeviceClockGetRate(scaler->DeviceId, 0, &hz) == OS_ETIMEOUT);
    CHECK(__FakeElapsedMs(&start) == DM_CONTROLLER_CALL_DEADLINE_MS);
    CHECK(g_fakeController.Abandoned == 2);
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

// Counts the entries of a device's plan that name node, and of those the
// ones without an owner. clockFirst is set when the first such entry is a
// clock and the last one a reset.
static void
__DvpPlanEntries(struct PlatformEntry* entry, uint32_t node, uint32_t* count, uint32_t* missing,
    int* clockFirst)
{
    const struct FdtPlatformDependency* first = NULL;
    const struct FdtPlatformDependency* last = NULL;

    *count = 0;
    *missing = 0;
    for (uint32_t i = 0; i < entry->Consumer.PlanCount; i++) {
        const struct FdtPlatformDependency* dependency = &entry->Consumer.Plan[i];

        if (dependency->NodeOffset != node) {
            continue;
        }
        if (first == NULL) {
            first = dependency;
        }
        last = dependency;
        (*count)++;
        if (DmDependencyFindOwner(dependency) == NULL) {
            (*missing)++;
        }
    }
    *clockFirst = first != NULL && first->Kind == FdtPlatformClock && last->Kind == FdtPlatformReset;
}

// The entry of a device's plan that names an I2C controller. The device must
// have one such entry, made from its own "ddc" property.
static const struct FdtPlatformDependency*
__DdcEntry(struct PlatformEntry* entry)
{
    const struct FdtPlatformDependency* found = NULL;

    for (uint32_t i = 0; i < entry->Consumer.PlanCount; i++) {
        if (entry->Consumer.Plan[i].Kind == FdtPlatformI2c) {
            CHECK(found == NULL);
            found = &entry->Consumer.Plan[i];
        }
    }
    CHECK(found != NULL && !strcmp(found->Property, "ddc"));
    CHECK(found->Consumer == entry->Firmware.FirmwareNode && found->ArgumentCount == 0 && !found->Fixed);
    return found;
}

// The device of the I2C controller that an HDMI node names. The two DDC
// controllers of a board share one compatible, so it is found by its node.
static struct PlatformEntry*
__DdcOf(struct PlatformBus* bus, struct PlatformEntry* hdmi)
{
    uint32_t node = __DdcEntry(hdmi)->NodeOffset;

    for (struct PlatformEntry* entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (entry->Firmware.FirmwareNode == node) {
            return entry;
        }
    }
    CHECK(0);
    return NULL;
}

// Prepares the device of an I2C controller and enables the kind, as the
// brcmstb driver does.
static void
__DdcStart(struct PlatformEntry* ddc)
{
    CHECK(__Stage(ddc, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(ddc->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EOK);
}

static void
__DdcStop(struct PlatformEntry* ddc)
{
    CHECK(DeviceControllerDisable(ddc->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EOK);
    CHECK(__Stage(ddc, DeviceStop) == OS_EOK);
    CHECK(ddc->Consumer.Controller == NULL);
}

// The mailbox driver of a board serves the firmware clocks.
static void
__FirmwareClocksStart(struct PlatformEntry* mailbox)
{
    memset(&g_fakeController, 0, sizeof(g_fakeController));
    memset(&g_manifest, 0, sizeof(g_manifest));
    g_manifest.CompatibleCount = 2;
    strcpy(g_manifest.Compatibles[0], "raspberrypi,firmware-gpio");
    strcpy(g_manifest.Compatibles[1], "raspberrypi,firmware-clocks");
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    memset(&g_manifest, 0, sizeof(g_manifest));
}

// The HDMI nodes of a board name the dvp node for a reset line and a clock.
// No code in deviced serves the dvp block any more: the HDMI nodes wait
// until a controller driver (brcm-soc, here a fake) enables the reset kind
// and the clock kind on the dvp node, and are released then. Enabling one
// kind alone keeps them waiting. Their firmware clocks are served by the
// mailbox driver, as on the board, and their I2C controllers work from the
// start. __DdcControllerBoard covers the wait for those.
static void
__DvpControllerBoard(struct PlatformBus* bus, const char* hdmi0Compatible, const char* hdmi1Compatible)
{
    struct PlatformEntry* dvp = __FindCompatible(bus, "brcm,brcm2711-dvp");
    struct PlatformEntry* mailbox = __FindCompatible(bus, "brcm,bcm2835-mbox");
    struct PlatformEntry* hdmi[2] = {
        __FindCompatible(bus, hdmi0Compatible),
        __FindCompatible(bus, hdmi1Compatible)
    };
    uint32_t              node;
    uint32_t              count;
    uint32_t              missing;
    int                   clockFirst;

    CHECK(dvp != NULL && mailbox != NULL && hdmi[0] != NULL && hdmi[1] != NULL);
    node = dvp->Firmware.FirmwareNode;
    // The dvp node itself names only a fixed clock, so it waits for nothing.
    CHECK(dvp->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(dvp->DeviceId));

    // Each HDMI node names the dvp node twice, its clock before its reset,
    // and neither has an owner yet.
    for (int i = 0; i < 2; i++) {
        __DvpPlanEntries(hdmi[i], node, &count, &missing, &clockFirst);
        CHECK(count == 2 && missing == 2 && clockFirst);
        CHECK(hdmi[i]->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(hdmi[i]->DeviceId));
    }

    // The I2C controllers and the firmware clocks get their owners. Only the
    // dvp entries are left.
    __ControllerJobsReset();
    for (int i = 0; i < 2; i++) {
        __DdcStart(__DdcOf(bus, hdmi[i]));
    }
    __FirmwareClocksStart(mailbox);
    for (int i = 0; i < 2; i++) {
        CHECK(hdmi[i]->Consumer.Binding == DmConsumerBindingWaiting);
        CHECK(DmConsumerWaitingCheck(&hdmi[i]->Consumer, DmWaitingLogNone));
    }

    // The clock kind alone, then the reset kind alone, keep them waiting.
    CHECK(__Stage(dvp, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(dvp->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(hdmi[0]->Consumer.Binding == DmConsumerBindingWaiting &&
        hdmi[1]->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(DeviceControllerDisable(dvp->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(DeviceControllerEnable(dvp->DeviceId, DEVICE_CONTROLLER_RESET) == OS_EOK);
    CHECK(hdmi[0]->Consumer.Binding == DmConsumerBindingWaiting &&
        hdmi[1]->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(g_controllerJobCount == 0);

    // With both kinds the HDMI nodes are released and handed to their
    // driver from a job.
    CHECK(DeviceControllerEnable(dvp->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    for (int i = 0; i < 2; i++) {
        __DvpPlanEntries(hdmi[i], node, &count, &missing, &clockFirst);
        CHECK(count == 2 && missing == 0);
        CHECK(hdmi[i]->Consumer.Binding == DmConsumerBindingAllowed);
    }
    CHECK(g_controllerJobCount == 2);
    __ControllerJobsRun();
    CHECK(DmDeviceIsBindable(hdmi[0]->DeviceId) && DmDeviceIsBindable(hdmi[1]->DeviceId));

    CHECK(DeviceControllerDisable(dvp->DeviceId, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Stage(dvp, DeviceStop) == OS_EOK);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
    CHECK(mailbox->Consumer.Controller == NULL && dvp->Consumer.Controller == NULL);
    for (int i = 0; i < 2; i++) {
        __DdcStop(__DdcOf(bus, hdmi[i]));
    }
}

static oserr_t
__TestI2cTarget(uint32_t node, uuid_t* deviceId, uuid_t* driverHandle)
{
    CHECK(__DependencyLockHeld());
    return DmControllerI2cTarget(node, deviceId, driverHandle);
}

// Reads one connection of a device through libddk and checks the whole answer.
// controller is the I2C controller it must name, or NULL when both IDs must be
// UUID_INVALID. count is the number of connections of the device.
static void
__CheckConnection(struct PlatformEntry* entry, uint32_t index, uint32_t count, struct PlatformEntry* controller)
{
    struct DeviceConnectionsRequest answer;
    struct DeviceConnectionsRequest expected = { 0 };

    expected.Version = DEVICE_CONNECTIONS_VERSION;
    expected.Index = index;
    expected.ConnectionCount = count;
    if (index != DEVICE_CONNECTIONS_DEVICE) {
        expected.Connection.Kind = DeviceConnectionI2c;
        expected.Connection.InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;
        expected.Connection.ControllerId = UUID_INVALID;
        expected.Connection.ControllerDriver = UUID_INVALID;
        if (controller != NULL) {
            expected.Connection.ControllerId = controller->DeviceId;
            CHECK(DmDeviceGetDriver(controller->DeviceId, 1, &expected.Connection.ControllerDriver) == OS_EOK);
            CHECK(expected.Connection.ControllerDriver != UUID_INVALID);
            CHECK(expected.Connection.ControllerDriver != expected.Connection.ControllerId);
        }
    }
    memset(&answer, 0xa5, sizeof(answer));
    CHECK(DeviceConnectionsQuery(entry->DeviceId, index, &answer) == OS_EOK);
    CHECK(!memcmp(&answer, &expected, sizeof(answer)));
}

// A connections request that must be refused with status. The buffer stays as
// it was.
static void
__CheckConnectionRefused(struct PlatformEntry* entry, uint32_t version, uint32_t index, size_t length,
    oserr_t status)
{
    struct DeviceConnectionsRequest request[2];
    struct DeviceConnectionsRequest before[2];

    memset(request, 0xa5, sizeof(request));
    request[0].Version = version;
    request[0].Index = index;
    memcpy(before, request, sizeof(request));
    CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_CONNECTIONS, &request[0], length) == status);
    CHECK(!memcmp(request, before, sizeof(request)));
}

// The requests that a device refuses, and a device without connections.
// hdmi names one I2C controller, plain none.
static void
__DdcRequestChecks(struct PlatformEntry* hdmi, struct PlatformEntry* plain)
{
    const size_t                    size = sizeof(struct DeviceConnectionsRequest);
    struct FdtPlatformDependency*   entry = (struct FdtPlatformDependency*)__DdcEntry(hdmi);
    struct DeviceConnectionsRequest answer;
    struct DeviceConnectionsRequest before;
    oserr_t                         planStatus;

    __CheckConnectionRefused(hdmi, DEVICE_CONNECTIONS_VERSION, 1, size, OS_ENOENT);
    __CheckConnectionRefused(hdmi, DEVICE_CONNECTIONS_VERSION - 1, 0, size, OS_EINVALPARAMS);
    __CheckConnectionRefused(hdmi, DEVICE_CONNECTIONS_VERSION + 1, 0, size, OS_EINVALPARAMS);
    __CheckConnectionRefused(hdmi, DEVICE_CONNECTIONS_VERSION, 0, size - 1, OS_EINVALPARAMS);
    __CheckConnectionRefused(hdmi, DEVICE_CONNECTIONS_VERSION, 0, size + 1, OS_EINVALPARAMS);
    CHECK(DmHandleIoctl(1, hdmi->DeviceId, OSIOCTLREQUEST_DEVICE_CONNECTIONS, NULL, size) == OS_EINVALPARAMS);

    // Only the device's own driver may ask.
    g_ioctlPrincipal = 2;
    CHECK(DeviceConnectionsQuery(hdmi->DeviceId, DEVICE_CONNECTIONS_DEVICE, &answer) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;

    // A failed query leaves the driver's copy as it was.
    memset(&answer, 0xa5, sizeof(answer));
    before = answer;
    CHECK(DeviceConnectionsQuery(hdmi->DeviceId, 1, &answer) == OS_ENOENT);
    CHECK(!memcmp(&answer, &before, sizeof(answer)));

    // A device that names no I2C controller has no connections. That is no
    // error, and there is no connection 0.
    __CheckConnection(plain, DEVICE_CONNECTIONS_DEVICE, 0, NULL);
    __CheckConnectionRefused(plain, DEVICE_CONNECTIONS_VERSION, 0, size, OS_ENOENT);

    // An entry that another node named is not the device's own.
    entry->Consumer++;
    __CheckConnection(hdmi, DEVICE_CONNECTIONS_DEVICE, 0, NULL);
    entry->Consumer--;

    // A plan that did not decode can't be answered from.
    planStatus = hdmi->Consumer.PlanStatus;
    hdmi->Consumer.PlanStatus = OS_EINVALPARAMS;
    __CheckConnectionRefused(hdmi, DEVICE_CONNECTIONS_VERSION, DEVICE_CONNECTIONS_DEVICE, size, OS_EINVALPARAMS);
    hdmi->Consumer.PlanStatus = planStatus;
}

// Each HDMI node names its own I2C controller in "ddc". It waits until the
// driver of that controller (brcmstb, here a fake) enables the I2C kind, and
// the controller of the other port does not release it. Its driver then asks
// deviced which controller it has. The answer is read through the libddk
// wrapper that the driver uses. Run after __DvpControllerBoard, which covers
// the first release of the HDMI nodes.
static void
__DdcControllerBoard(struct PlatformBus* bus, const char* hdmi0Compatible, const char* ddc0Name,
    const char* hdmi1Compatible, const char* ddc1Name)
{
    struct PlatformEntry* mailbox = __FindCompatible(bus, "brcm,bcm2835-mbox");
    struct PlatformEntry* dvp = __FindCompatible(bus, "brcm,brcm2711-dvp");
    struct PlatformEntry* hdmi[2] = {
        __FindCompatible(bus, hdmi0Compatible),
        __FindCompatible(bus, hdmi1Compatible)
    };
    struct PlatformEntry* ddc[2];
    unsigned int          requests;
    uint32_t              entries = 0;
    char                  line[160];

    CHECK(mailbox != NULL && dvp != NULL && hdmi[0] != NULL && hdmi[1] != NULL);

    // Each port names its own controller. No other device of the board names
    // one, and the controllers wait for nothing.
    ddc[0] = __DdcOf(bus, hdmi[0]);
    ddc[1] = __DdcOf(bus, hdmi[1]);
    CHECK(ddc[0] == __EntryNamed(bus, ddc0Name) && ddc[1] == __EntryNamed(bus, ddc1Name));
    for (struct PlatformEntry* entry = bus->Entries; entry != NULL; entry = entry->Next) {
        for (uint32_t i = 0; i < entry->Consumer.PlanCount; i++) {
            entries += entry->Consumer.Plan[i].Kind == FdtPlatformI2c;
        }
    }
    CHECK(entries == 2);
    for (int i = 0; i < 2; i++) {
        CHECK(ddc[i]->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(ddc[i]->DeviceId));
    }

    // Every other owner of the HDMI nodes works. Both nodes are held back as
    // at their publication, now for their I2C controller alone, and the log
    // line names it.
    __ControllerJobsReset();
    __FirmwareClocksStart(mailbox);
    CHECK(__Stage(dvp, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(dvp->DeviceId, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    for (int i = 0; i < 2; i++) {
        CHECK(DmConsumerWaitingMark(&hdmi[i]->Consumer, &bus->Lock, DmWaitingLogNotice));
        snprintf(line, sizeof(line), "Platform: %s waits for I2C controller %s before its driver can start "
                 "(1 of %u dependencies have no owner)", hdmi[i]->Consumer.Name, ddc[i]->Consumer.Name,
                 hdmi[i]->Consumer.PlanCount);
        CHECK(!strcmp(g_logLast, line));

        // The connection is there, and nothing serves it yet.
        __CheckConnection(hdmi[i], DEVICE_CONNECTIONS_DEVICE, 1, NULL);
        __CheckConnection(hdmi[i], 0, 1, NULL);
    }

    // The driver must have prepared the controller. The controller of the
    // second port releases that port only.
    CHECK(DeviceControllerEnable(ddc[1]->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    __DdcStart(ddc[1]);
    CHECK(hdmi[0]->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(hdmi[1]->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 1);
    __CheckConnection(hdmi[0], 0, 1, NULL);
    __CheckConnection(hdmi[1], 0, 1, ddc[1]);

    // The controller of the first port releases the first port.
    __DdcStart(ddc[0]);
    CHECK(ddc[0]->Consumer.Controller->I2cNode == ddc[0]->Firmware.FirmwareNode);
    CHECK(hdmi[0]->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 2);
    __ControllerJobsRun();
    __CheckConnection(hdmi[0], DEVICE_CONNECTIONS_DEVICE, 1, NULL);
    __CheckConnection(hdmi[0], 0, 1, ddc[0]);
    __CheckConnection(hdmi[1], 0, 1, ddc[1]);
    __DdcRequestChecks(hdmi[0], ddc[0]);

    // While HDMI0 is prepared, the driver of its controller can neither
    // disable the kind nor stop. The controller of HDMI1 has no user.
    CHECK(__Stage(hdmi[0], DevicePrepare) == OS_EOK);
    CHECK(DmI2cUsers(ddc[0]->Consumer.Controller) == 1 && DmI2cUsers(ddc[1]->Consumer.Controller) == 0);
    CHECK(DeviceControllerDisable(ddc[0]->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    CHECK(__Stage(ddc[0], DeviceStop) == OS_EBUSY);
    __CheckConnection(hdmi[0], 0, 1, ddc[0]);
    __DdcStop(ddc[1]);
    __CheckConnection(hdmi[1], 0, 1, NULL);

    // The driver of the controller ends. The connection stays and has no
    // controller to send to. HDMI0 would wait again, and a new run of the
    // driver has to wait until HDMI0 has stopped.
    __TestLock(bus);
    DmControllerEnd(&ddc[0]->Consumer);
    __TestUnlock(bus);
    CHECK(ddc[0]->Consumer.Controller != NULL && ddc[0]->Consumer.Controller->State == DmControllerEnded);
    __CheckConnection(hdmi[0], DEVICE_CONNECTIONS_DEVICE, 1, NULL);
    __CheckConnection(hdmi[0], 0, 1, NULL);
    __TestLock(bus);
    CHECK(DmConsumerWaitingCheck(&hdmi[0]->Consumer, DmWaitingLogNone));
    __TestUnlock(bus);
    CHECK(DeviceControllerEnable(ddc[0]->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    CHECK(__Stage(hdmi[0], DeviceStop) == OS_EOK);
    CHECK(ddc[0]->Consumer.Controller == NULL);
    CHECK(DeviceControllerEnable(ddc[0]->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EOK);
    __CheckConnection(hdmi[0], 0, 1, ddc[0]);

    // A prepare and a stop of HDMI0 send the clock and reset requests of its
    // other owners. The connections requests send nothing.
    requests = g_fakeController.Requests;
    __CheckConnection(hdmi[0], 0, 1, ddc[0]);
    CHECK(g_fakeController.Requests == requests);

    __DdcStop(ddc[0]);
    CHECK(DeviceControllerDisable(dvp->DeviceId, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Stage(dvp, DeviceStop) == OS_EOK);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
    CHECK(mailbox->Consumer.Controller == NULL && dvp->Consumer.Controller == NULL);
}

// The V3D node names the pm node for its power domain and its reset. No code
// in deviced serves the pm block any more: the V3D waits until a controller
// driver (brcm-soc, here a fake) enables the power domain kind and the reset
// kind on the pm node, and is released then. One kind alone keeps it
// waiting. Its plan lists the power domain first, then the clock, then the
// reset, which the pm block of brcm-soc relies on. Its firmware clock is
// served by the mailbox driver, as on the board.
static void
__PmControllerBoard(struct PlatformBus* bus, const char* v3dCompatible, const char* pmCompatible)
{
    struct PlatformEntry*               v3d = __FindCompatible(bus, v3dCompatible);
    struct PlatformEntry*               pm = __FindCompatible(bus, pmCompatible);
    struct PlatformEntry*               mailbox = __FindCompatible(bus, "brcm,bcm2835-mbox");
    const struct FdtPlatformDependency* plan;
    const struct FdtResources*          clock;
    uint32_t                            node;

    CHECK(v3d != NULL && pm != NULL && mailbox != NULL);
    node = pm->Firmware.FirmwareNode;
    CHECK(pm->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(pm->DeviceId));

    // Power domain 1, then firmware clock 5, then reset 0.
    CHECK(v3d->Consumer.PlanStatus == OS_EOK && v3d->Consumer.PlanCount == 3);
    plan = v3d->Consumer.Plan;
    CHECK(plan[0].Kind == FdtPlatformPower && plan[0].NodeOffset == node && plan[0].Arguments[0] == 1);
    CHECK(plan[1].Kind == FdtPlatformClock && plan[1].Arguments[0] == 5);
    clock = FdtTreeNode(bus->Tree, plan[1].NodeOffset);
    CHECK(clock != NULL && FdtCompatible(&clock->View, "raspberrypi,firmware-clocks"));
    CHECK(plan[2].Kind == FdtPlatformReset && plan[2].NodeOffset == node && plan[2].Arguments[0] == 0);
    CHECK(DmDependencyFindOwner(&plan[0]) == NULL && DmDependencyFindOwner(&plan[2]) == NULL);
    CHECK(v3d->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(v3d->DeviceId));

    // The firmware clock gets its owner. Only the pm entries are left.
    memset(&g_fakeController, 0, sizeof(g_fakeController));
    memset(&g_manifest, 0, sizeof(g_manifest));
    g_manifest.CompatibleCount = 2;
    strcpy(g_manifest.Compatibles[0], "raspberrypi,firmware-gpio");
    strcpy(g_manifest.Compatibles[1], "raspberrypi,firmware-clocks");
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    __ControllerJobsReset();
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    memset(&g_manifest, 0, sizeof(g_manifest));
    CHECK(DmDependencyFindOwner(&plan[1]) != NULL);
    CHECK(v3d->Consumer.Binding == DmConsumerBindingWaiting);
    // Other devices that waited for firmware clocks are handed over first.
    __ControllerJobsRun();
    __ControllerJobsReset();

    // The power domain kind alone, then the reset kind alone, keep it
    // waiting.
    CHECK(__Stage(pm, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(pm->DeviceId, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(v3d->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(DeviceControllerDisable(pm->DeviceId, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(DeviceControllerEnable(pm->DeviceId, DEVICE_CONTROLLER_RESET) == OS_EOK);
    CHECK(v3d->Consumer.Binding == DmConsumerBindingWaiting && g_controllerJobCount == 0);

    // With both kinds the V3D is released and handed to its driver.
    CHECK(DeviceControllerEnable(pm->DeviceId, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(DmDependencyFindOwner(&plan[0]) != NULL && DmDependencyFindOwner(&plan[2]) != NULL);
    CHECK(v3d->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 1);
    __ControllerJobsRun();
    CHECK(DmDeviceIsBindable(v3d->DeviceId));

    CHECK(DeviceControllerDisable(pm->DeviceId, DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET) == OS_EOK);
    CHECK(__Stage(pm, DeviceStop) == OS_EOK);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
    CHECK(mailbox->Consumer.Controller == NULL && pm->Consumer.Controller == NULL);
}
