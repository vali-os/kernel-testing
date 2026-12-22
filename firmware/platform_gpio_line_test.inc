/*
 * The GPIO lines that a driver sets itself (OSIOCTLREQUEST_GPIO_LINE): the
 * GPIO line entries of the plan, the wait for the line's
 * controller, the user count of the controller while the device is prepared,
 * the request through the libddk wrappers, and its refusals. Uses gpio@6700,
 * reg-line and lined@6800 of platform_fixtures.py (gpio_lines).
 */

#include <ddk/devices/gpio-line.h>

// The line of lined@6800 that the request names.
static DeviceGpioLine_t
__Line(struct PlatformEntry* entry, uint32_t depth, uint32_t index, const char* property, uint32_t item)
{
    DeviceGpioLine_t line = {
        .Device = entry->DeviceId,
        .Depth = depth,
        .NodeIndex = index,
        .Property = property,
        .Entry = item
    };
    return line;
}

// Sends one request without the wrapper, so a test can give what the
// wrapper refuses itself.
static oserr_t
__LineRaw(struct PlatformEntry* entry, struct DeviceGpioLineRequest* request)
{
    return DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_GPIO_LINE, request, sizeof(*request));
}

static struct DeviceGpioLineRequest
__LineRequest(uint32_t depth, uint32_t index, const char* property, uint32_t entry, uint32_t operation, uint32_t level)
{
    struct DeviceGpioLineRequest request = {
        .Version = DEVICE_GPIO_LINE_VERSION,
        .Depth = depth,
        .NodeIndex = index,
        .Entry = entry,
        .Operation = operation,
        .Level = level
    };

    snprintf(request.Property, sizeof(request.Property), "%s", property);
    return request;
}

// The plan of lined@6800 holds one entry for each line it may set: its own
// three in property order, then phy@1's and c's in firmware order. relay-gpios
// names its own controller sub@0, off is disabled, and d is four levels down.
// gpio@6700 names a line of itself and has a hog, so its plan has no line.
static void
__GpioLinePlan(struct PlatformBus* bus, struct PlatformEntry* lined, struct PlatformEntry* gpio)
{
    static const struct {
        const char* Consumer;
        const char* Property;
        uint32_t    Line;
        uint32_t    Flags;
    } expected[] = {
        { "lined@6800", "reset-gpios", 1, 0 },
        { "lined@6800", "enable-gpios", 2, 1 },
        { "lined@6800", "power-gpios", 10, 0 },
        { "phy@1", "reset-gpios", 3, 1 },
        { "c", "y-gpios", 7, 0 }
    };
    uint32_t controller = __Phandle(bus, 243);

    CHECK(lined->Consumer.PlanStatus == OS_EOK && lined->Consumer.PlanCount == 5);
    for (uint32_t i = 0; i < 5; i++) {
        const struct FdtPlatformDependency* entry = &lined->Consumer.Plan[i];

        CHECK(entry->Kind == FdtPlatformGpio && !entry->Fixed && entry->NodeOffset == controller);
        CHECK(entry->Consumer == __NodeNamed(bus, expected[i].Consumer));
        CHECK(!strcmp(entry->Property, expected[i].Property) && entry->ArgumentCount == 2);
        CHECK(entry->Arguments[0] == expected[i].Line && entry->Arguments[1] == expected[i].Flags);
    }
    CHECK(gpio->Consumer.PlanStatus == OS_EOK && gpio->Consumer.PlanCount == 0);
}

// lined@6800 waits until gpio@6700 enables its GPIO kind, and is released
// by that enable. The controller's own device waits for nothing.
static void
__GpioLineWaiting(struct PlatformBus* bus, struct PlatformEntry* lined, struct PlatformEntry* gpio)
{
    struct FdtPlatformDependency line = { .Kind = FdtPlatformGpio, .NodeOffset = __Phandle(bus, 243) };

    CHECK(lined->Consumer.Binding == DmConsumerBindingWaiting && gpio->Consumer.Binding == DmConsumerBindingAllowed);
    __TestLock(bus);
    CHECK(DmDependencyFindOwner(&line) == NULL);
    CHECK(DmConsumerWaitingCheck(&lined->Consumer, DmWaitingLogNone));
    __TestUnlock(bus);

    CHECK(__Stage(gpio, DevicePrepare) == OS_EOK);
    __ControllerJobsReset();
    CHECK(DeviceControllerEnable(gpio->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(lined->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount >= 1);
    __ControllerJobsRun();
    __TestLock(bus);
    CHECK(DmDependencyFindOwner(&line) != NULL && DmDependencyUsers(line.NodeOffset, FdtPlatformGpio) == 0);
    CHECK(!DmConsumerWaitingCheck(&lined->Consumer, DmWaitingLogNone));
    __TestUnlock(bus);
}

static unsigned int          g_lineChecks;
static struct PlatformEntry* g_lineDevice;

// Runs while the request to the controller driver is out: the device is
// busy, and no bus lock and no dependency lock is held. __FakeSend checks
// that the controller's operation lock is held.
static void
__GpioLineDuringCall(void)
{
    CHECK(DmConsumerIsBusy(&g_lineDevice->Consumer));
    CHECK(!__DependencyLockHeld() && !__BusLockHeld());
    g_lineChecks++;
}

// Every operation, with an active-high and an active-low line, on the
// device's own node and on nodes below it, named by depth and index.
static void
__GpioLineOperations(struct PlatformEntry* lined, struct DmController* controller)
{
    DeviceGpioLine_t reset = __Line(lined, 0, 0, "reset-gpios", 0);
    DeviceGpioLine_t enable = __Line(lined, 1, 0, "enable-gpios", 0);
    DeviceGpioLine_t phy = __Line(lined, 1, 1, "reset-gpios", 0);
    DeviceGpioLine_t deep = __Line(lined, 3, 6, "y-gpios", 0);
    uint32_t         level = 7;

    // The device is a GPIO user of the controller once for each line entry.
    CHECK(controller->GpioUsers == 5 && DmGpioLinesUsers(controller) == 5);

    g_lineDevice = lined;
    g_duringDriverCall = __GpioLineDuringCall;
    CHECK(DeviceGpioLineSetOutput(&reset, DEVICE_GPIO_LINE_ASSERTED) == OS_EOK);
    CHECK(g_lineChecks == 1);
    CHECK(g_fakeController.Directions[1] == CTT_GPIO_DIRECTION_OUTPUT && g_fakeController.Lines[1] == 1);
    CHECK(DeviceGpioLineSet(&reset, DEVICE_GPIO_LINE_RELEASED) == OS_EOK && g_fakeController.Lines[1] == 0);
    g_fakeController.Lines[1] = 1;
    CHECK(DeviceGpioLineGet(&reset, &level) == OS_EOK && level == DEVICE_GPIO_LINE_ASSERTED);

    // An active-low line has the other wire level.
    CHECK(DeviceGpioLineSetOutput(&enable, DEVICE_GPIO_LINE_ASSERTED) == OS_EOK);
    CHECK(g_fakeController.Directions[2] == CTT_GPIO_DIRECTION_OUTPUT && g_fakeController.Lines[2] == 0);
    CHECK(DeviceGpioLineSet(&enable, DEVICE_GPIO_LINE_RELEASED) == OS_EOK && g_fakeController.Lines[2] == 1);
    CHECK(DeviceGpioLineGet(&enable, &level) == OS_EOK && level == DEVICE_GPIO_LINE_RELEASED);
    g_fakeController.Lines[2] = 0;
    CHECK(DeviceGpioLineGet(&enable, &level) == OS_EOK && level == DEVICE_GPIO_LINE_ASSERTED);

    // phy@1 is node 1 at depth 1, c is node 6 at depth 3.
    CHECK(DeviceGpioLineSetOutput(&phy, DEVICE_GPIO_LINE_ASSERTED) == OS_EOK && g_fakeController.Lines[3] == 0);
    CHECK(DeviceGpioLineSetOutput(&deep, DEVICE_GPIO_LINE_ASSERTED) == OS_EOK && g_fakeController.Lines[7] == 1);

    // A failed driver request reaches the driver of the device as a failure
    // of the controller.
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DeviceGpioLineSet(&reset, DEVICE_GPIO_LINE_ASSERTED) == OS_EDEVFAULT);
    g_fakeController.Result = OS_EBUSY;
    CHECK(DeviceGpioLineSet(&reset, DEVICE_GPIO_LINE_ASSERTED) == OS_EBUSY);
    g_fakeController.Result = OS_EOK;
    CHECK(controller->GpioUsers == 5);
}

// Every refusal answers before the controller is asked.
static void
__GpioLineRefusals(struct PlatformEntry* lined)
{
    struct DeviceGpioLineRequest request;
    DeviceGpioLine_t             line;
    unsigned int                 requests = g_fakeController.GpioRequests;
    uint32_t                     level;

    // Another process, a node past the set, a depth above the limit, a
    // disabled node, no GPIO property, a missing property, an entry past the
    // last, a line that a regulator drives, and a line whose controller is
    // the device's own node sub@0.
    line = __Line(lined, 0, 0, "reset-gpios", 0);
    g_ioctlPrincipal = 2;
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;
    line = __Line(lined, 0, 1, "reset-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_ENOENT);
    line = __Line(lined, 1, 7, "reset-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_ENOENT);
    line = __Line(lined, DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1, 0, "reset-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EINVALPARAMS);
    line = __Line(lined, 1, 2, "reset-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_ENOENT);
    line = __Line(lined, 0, 0, "reg", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EINVALPARAMS);
    line = __Line(lined, 0, 0, "gpio", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EINVALPARAMS);
    line = __Line(lined, 0, 0, "missing-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_ENOENT);
    line = __Line(lined, 0, 0, "reset-gpios", 1);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_ENOENT);
    line = __Line(lined, 0, 0, "power-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EPERMISSIONS);
    line = __Line(lined, 0, 0, "relay-gpios", 0);
    CHECK(DeviceGpioLineGet(&line, &level) == OS_EPERMISSIONS);

    // The wrapper refuses a broken call itself.
    line = __Line(lined, 0, 0, "reset-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, 2) == OS_EINVALPARAMS);
    CHECK(DeviceGpioLineSet(NULL, DEVICE_GPIO_LINE_ASSERTED) == OS_EINVALPARAMS);
    CHECK(DeviceGpioLineGet(&line, NULL) == OS_EINVALPARAMS);
    line.Property = "a-name-that-is-far-too-long-gpios";
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EINVALPARAMS);

    // deviced refuses what the wrapper would not send: another version, an
    // unknown operation, a level above asserted, a name without its end.
    request = __LineRequest(0, 0, "reset-gpios", 0, DeviceGpioLineSetLevel, DEVICE_GPIO_LINE_ASSERTED);
    request.Version = 2;
    CHECK(__LineRaw(lined, &request) == OS_EINVALPARAMS);
    request = __LineRequest(0, 0, "reset-gpios", 0, 4, DEVICE_GPIO_LINE_ASSERTED);
    CHECK(__LineRaw(lined, &request) == OS_EINVALPARAMS);
    request = __LineRequest(0, 0, "reset-gpios", 0, DeviceGpioLineOutput, 2);
    CHECK(__LineRaw(lined, &request) == OS_EINVALPARAMS);
    request = __LineRequest(0, 0, "reset-gpios", 0, DeviceGpioLineSetLevel, DEVICE_GPIO_LINE_ASSERTED);
    memset(request.Property, 'x', sizeof(request.Property));
    CHECK(__LineRaw(lined, &request) == OS_EINVALPARAMS);
    CHECK(DmHandleIoctl(1, lined->DeviceId, OSIOCTLREQUEST_GPIO_LINE, &request, sizeof(request) - 1) ==
          OS_EINVALPARAMS);
    CHECK(g_fakeController.GpioRequests == requests);
}

// The user count of the controller: up at prepare, down at stop, at the
// cleanup after the driver ended and after a prepare that failed part way.
static void
__GpioLineUsers(struct PlatformEntry* lined, struct DmController* controller)
{
    DeviceGpioLine_t line = __Line(lined, 0, 0, "reset-gpios", 0);

    CHECK(__Stage(lined, DeviceStop) == OS_EOK);
    CHECK(controller->GpioUsers == 0 && DmGpioLinesUsers(controller) == 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EBUSY);

    CHECK(__Stage(lined, DevicePrepare) == OS_EOK && controller->GpioUsers == 5);
    __LostRun(lined);
    CHECK(controller->GpioUsers == 0 && DmGpioLinesUsers(controller) == 0);
    CHECK(lined->Consumer.Preparation == NULL);

    // The third acquire overflows the count, so the prepare fails, and the
    // two acquired lines are given back.
    controller->GpioUsers = UINT32_MAX - 2;
    CHECK(__Stage(lined, DevicePrepare) == OS_EOVERFLOW);
    CHECK(controller->GpioUsers == UINT32_MAX - 2 && DmGpioLinesUsers(controller) == 0);
    CHECK(lined->Consumer.Preparation == NULL);
    controller->GpioUsers = 0;
}

// The controller disables its GPIO kind once no device uses a line, which
// takes its line owner away, so lined@6800 waits again. A new enable brings
// it back.
static void
__GpioLineDisable(struct PlatformBus* bus, struct PlatformEntry* lined, struct PlatformEntry* gpio)
{
    struct FdtPlatformDependency line = { .Kind = FdtPlatformGpio, .NodeOffset = __Phandle(bus, 243) };

    CHECK(DeviceControllerDisable(gpio->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    __TestLock(bus);
    CHECK(DmDependencyFindOwner(&line) == NULL && DmConsumerWaitingCheck(&lined->Consumer, DmWaitingLogNone));
    __TestUnlock(bus);
    CHECK(__Stage(lined, DevicePrepare) == OS_ENOTSUPPORTED);
    CHECK(DeviceControllerEnable(gpio->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    __ControllerJobsRun();
    __TestLock(bus);
    CHECK(DmDependencyFindOwner(&line) != NULL && !DmConsumerWaitingCheck(&lined->Consumer, DmWaitingLogNone));
    __TestUnlock(bus);
}

// The controller ends while lined@6800 is prepared: a request answers
// OS_ENOTCONNECTED without a call, the stop completes without one, and a new
// prepare waits for a controller again.
static void
__GpioLineEnded(struct PlatformBus* bus, struct PlatformEntry* lined, struct PlatformEntry* gpio)
{
    DeviceGpioLine_t             line = __Line(lined, 0, 0, "reset-gpios", 0);
    struct FdtPlatformDependency ended = { .Kind = FdtPlatformGpio, .NodeOffset = __Phandle(bus, 243) };
    unsigned int                 requests;

    CHECK(__Stage(lined, DevicePrepare) == OS_EOK);
    __TestLock(bus);
    DmControllerEnd(&gpio->Consumer);
    // The record stays while lined@6800 holds its lines, but it takes no
    // new user: a device that names its lines waits again.
    CHECK(gpio->Consumer.Controller != NULL && DmDependencyFindOwner(&ended) == NULL);
    CHECK(DmConsumerWaitingCheck(&lined->Consumer, DmWaitingLogNone));
    __TestUnlock(bus);
    requests = g_fakeController.GpioRequests;
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_ENOTCONNECTED);
    CHECK(g_fakeController.GpioRequests == requests);
    CHECK(__Stage(lined, DeviceStop) == OS_EOK && g_fakeController.GpioRequests == requests);
    CHECK(gpio->Consumer.Controller == NULL);
    CHECK(__Stage(lined, DevicePrepare) == OS_ENOTSUPPORTED);
    CHECK(__Stage(gpio, DeviceStop) == OS_EOK);
}

static void
__GpioLineSynthetic(struct PlatformBus* bus)
{
    struct PlatformEntry* lined = __EntryNamed(bus, "lined@6800");
    struct PlatformEntry* gpio = __EntryNamed(bus, "gpio@6700");
    struct DmController*  controller;
    DeviceGpioLine_t      line = __Line(lined, 0, 0, "reset-gpios", 0);

    memset(&g_fakeController, 0, sizeof(g_fakeController));
    __GpioLinePlan(bus, lined, gpio);
    __GpioLineWaiting(bus, lined, gpio);
    controller = gpio->Consumer.Controller;
    CHECK(controller != NULL && controller->GpioUsers == 0);

    // Nothing is set before the device is prepared.
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EBUSY);
    CHECK(__Stage(lined, DevicePrepare) == OS_EOK);
    // The controller cannot leave while a device uses its lines.
    CHECK(DeviceControllerDisable(gpio->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EBUSY);
    __GpioLineOperations(lined, controller);
    __GpioLineRefusals(lined);

    // The controller's own device has no line entry: the "gpios" of its hog
    // names a line without a phandle, and its own line would make it wait
    // for itself.
    line = __Line(gpio, 1, 1, "gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EINVALPARAMS);
    line = __Line(gpio, 0, 0, "ready-gpios", 0);
    CHECK(DeviceGpioLineSet(&line, DEVICE_GPIO_LINE_ASSERTED) == OS_EPERMISSIONS);
    __GpioLineUsers(lined, controller);
    __GpioLineDisable(bus, lined, gpio);
    __GpioLineEnded(bus, lined, gpio);
}

// The Pi 4 tree with a reset line on the GENET PHY (pi4-genet-reset of
// shared-tree-test.sh): line 1 of the firmware GPIO expander, active low.
// (Line 5 would be refused: regulator-cam1 drives it.)
// GENET waits for the expander's GPIO kind through the line entry of its
// plan, and prepares once the mailbox driver has enabled it. Its driver then
// sets the line itself: the PHY is node 2 at depth 2, below mdio@e14.
static void
__GenetResetLine(struct PlatformBus* bus, struct PlatformEntry* genet)
{
    struct PlatformEntry*               mailbox = __FindCompatible(bus, "brcm,bcm2835-mbox");
    const struct FdtPlatformDependency* line;
    DeviceGpioLine_t                    reset = __Line(genet, 2, 2, "reset-gpios", 0);

    memset(&g_fakeController, 0, sizeof(g_fakeController));
    CHECK(mailbox != NULL && genet->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(genet->Consumer.PlanCount != 0);
    line = &genet->Consumer.Plan[genet->Consumer.PlanCount - 1];
    CHECK(line->Kind == FdtPlatformGpio && line->Arguments[0] == 1 && line->Arguments[1] == 1);
    CHECK(!strcmp(line->Property, "reset-gpios"));
    CHECK(__Stage(genet, DevicePrepare) == OS_ENOTSUPPORTED);

    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    __ControllerJobsReset();
    memset(&g_manifest, 0, sizeof(g_manifest));
    CHECK(__ControllerRequest(mailbox, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(genet->Consumer.Binding == DmConsumerBindingAllowed);
    __ControllerJobsRun();

    CHECK(__Stage(genet, DevicePrepare) == OS_EOK);
    CHECK(DeviceGpioLineSetOutput(&reset, DEVICE_GPIO_LINE_ASSERTED) == OS_EOK);
    CHECK(g_fakeController.Directions[1] == CTT_GPIO_DIRECTION_OUTPUT && g_fakeController.Lines[1] == 0);
    CHECK(DeviceGpioLineSet(&reset, DEVICE_GPIO_LINE_RELEASED) == OS_EOK && g_fakeController.Lines[1] == 1);

    CHECK(__Stage(genet, DeviceStop) == OS_EOK);
    CHECK(__ControllerRequest(mailbox, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
}
