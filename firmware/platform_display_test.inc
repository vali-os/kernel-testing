/*
 * The firmware display stop request of the platform bus: the firmware kind
 * of a controller, the scaler rule, forwarding to the fake firmware driver of
 * platform_controller_test.inc, the error mapping, and the libddk wrapper.
 * The rules run on the synthetic tree, the forwarding on the Pi 4 and the
 * Compute Module 5 trees with their display overlay, where the scaler is
 * enabled and its clocks belong to the firmware clocks behind the mailbox.
 */

#include <ddk/devices/clock.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/display.h>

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

// The HDMI nodes of a board name the dvp node for a reset line and a clock.
// No code in deviced serves the dvp block any more: the HDMI nodes wait
// until a controller driver (brcm-soc, here a fake) enables the reset kind
// and the clock kind on the dvp node, and are released then. Enabling one
// kind alone keeps them waiting. Their firmware clocks are served by the
// mailbox driver, as on the board.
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

    // The firmware clocks get their owner. Only the dvp entries are left.
    memset(&g_fakeController, 0, sizeof(g_fakeController));
    memset(&g_manifest, 0, sizeof(g_manifest));
    g_manifest.CompatibleCount = 2;
    strcpy(g_manifest.Compatibles[0], "raspberrypi,firmware-gpio");
    strcpy(g_manifest.Compatibles[1], "raspberrypi,firmware-clocks");
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    __ControllerJobsReset();
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    memset(&g_manifest, 0, sizeof(g_manifest));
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
}

// The I2C controller that reads the description of the monitor on HDMI0 (ddc0)
// works as an I2C controller for deviced. Nothing depends on it yet: deviced
// does not read the "ddc" property of the HDMI nodes, so no plan of the board
// names an I2C controller, and enabling the kind releases no device. The
// decode of "ddc" (part B of stage 1c in docs/display-modes-hotplug-design.md)
// changes that, and must change this test with it.
static void
__DdcControllerBoard(struct PlatformBus* bus, const char* ddcName, const char* hdmi0Compatible)
{
    struct PlatformEntry*        ddc = __EntryNamed(bus, ddcName);
    struct PlatformEntry*        hdmi = __FindCompatible(bus, hdmi0Compatible);
    struct FdtPlatformDependency dependency = { .Kind = FdtPlatformI2c, .Property = "ddc" };
    struct DmDependencyConsumer  consumer;
    char                         waits[96];

    CHECK(hdmi != NULL && ddc->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(ddc->DeviceId));
    for (struct PlatformEntry* entry = bus->Entries; entry != NULL; entry = entry->Next) {
        for (uint32_t i = 0; i < entry->Consumer.PlanCount; i++) {
            CHECK(entry->Consumer.Plan[i].Kind != FdtPlatformI2c);
        }
    }

    // A made-up device whose plan names the controller waits for it, and the
    // log line names the kind.
    dependency.NodeOffset = ddc->Firmware.FirmwareNode;
    consumer = ddc->Consumer;
    consumer.Plan = &dependency;
    consumer.PlanCount = 1;
    snprintf(waits, sizeof(waits), "waits for I2C controller %s before", ddcName);
    __TestLock(bus);
    CHECK(DmConsumerWaitingCheck(&consumer, DmWaitingLogNotice));
    __TestUnlock(bus);
    CHECK(strstr(g_logLast, waits) != NULL);

    // The driver of the controller must have prepared it.
    __ControllerJobsReset();
    CHECK(DeviceControllerEnable(ddc->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    CHECK(__Stage(ddc, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(ddc->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EOK);
    CHECK(ddc->Consumer.Controller->I2cNode == ddc->Firmware.FirmwareNode);
    __TestLock(bus);
    CHECK(!DmConsumerWaitingCheck(&consumer, DmWaitingLogNone));
    __TestUnlock(bus);

    // The HDMI node still waits for its other controllers, and no device was
    // handed to a driver.
    CHECK(hdmi->Consumer.Binding == DmConsumerBindingWaiting && g_controllerJobCount == 0);

    // An enabled controller cannot be stopped. Disabled, its owner is gone.
    CHECK(__Stage(ddc, DeviceStop) == OS_EBUSY);
    CHECK(DeviceControllerDisable(ddc->DeviceId, DEVICE_CONTROLLER_I2C) == OS_EOK);
    CHECK(ddc->Consumer.Controller == NULL);
    __TestLock(bus);
    CHECK(DmConsumerWaitingCheck(&consumer, DmWaitingLogNone));
    __TestUnlock(bus);
    CHECK(__Stage(ddc, DeviceStop) == OS_EOK);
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
