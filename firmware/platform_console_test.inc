// The kernel's serial port on the platform bus (requests/console.c).
//
// The kernel calls are fakes with scripted answers. Every console call and
// every dependency acquire and release of platform_runtime_test.inc is written
// to g_consoleCalls, one letter each, so a case can check the order:
// 'c' console release, 'u' console resume, 'a' dependency acquire (also one
// that fails) and 'r' dependency release.

// The register address the fake kernel reports for its port.
#define CONSOLE_ADDRESS 0x7e201000ULL
#define CONSOLE_LENGTH  0x200ULL

static oserr_t      g_consoleQueryStatus;
static uint64_t     g_consoleQueryAddress;
static unsigned int g_consoleQueries;
static oserr_t      g_consoleReleaseStatus;
static oserr_t      g_consoleResumeStatus;
static uuid_t       g_consoleDevice;
static char         g_consoleCalls[64];
static size_t       g_consoleCallCount;

static void
__ConsoleCall(char call)
{
    // Other cases prepare devices too. Their calls are not checked, so a
    // full record is simply not written further.
    if (g_consoleCallCount + 1 < sizeof(g_consoleCalls)) {
        g_consoleCalls[g_consoleCallCount++] = call;
        g_consoleCalls[g_consoleCallCount] = '\0';
    }
}

static void
__ConsoleReset(oserr_t queryStatus, uint64_t address)
{
    g_consoleQueryStatus   = queryStatus;
    g_consoleQueryAddress  = address;
    g_consoleReleaseStatus = OS_EOK;
    g_consoleResumeStatus  = OS_EOK;
    g_consoleDevice        = UUID_INVALID;
    g_consoleCalls[0]      = '\0';
    g_consoleCallCount     = 0;
}

static void
__ConsoleClearCalls(void)
{
    g_consoleCalls[0]  = '\0';
    g_consoleCallCount = 0;
}

oserr_t
OSKernelLogConsoleQuery(OSKernelLogConsoleInfo_t* info)
{
    CHECK(info != NULL);
    g_consoleQueries++;
    if (g_consoleQueryStatus != OS_EOK) {
        return g_consoleQueryStatus;
    }
    info->State   = g_consoleQueryAddress != 0 ? OSLOGCONSOLE_KERNEL : OSLOGCONSOLE_NONE;
    info->Device  = UUID_INVALID;
    info->Address = g_consoleQueryAddress;
    info->Length  = g_consoleQueryAddress != 0 ? CONSOLE_LENGTH : 0;
    return OS_EOK;
}

oserr_t
OSKernelLogConsoleRelease(uuid_t device)
{
    __ConsoleCall('c');
    g_consoleDevice = device;
    return g_consoleReleaseStatus;
}

oserr_t
OSKernelLogConsoleResume(uuid_t device)
{
    // The port goes back to the device it was released to.
    CHECK(device == g_consoleDevice);
    __ConsoleCall('u');
    return g_consoleResumeStatus;
}

// Returns the plan entry of entry with the given kind and first argument,
// or NULL.
static struct FdtPlatformDependency*
__ConsolePlanEntry(struct PlatformEntry* entry, enum FdtPlatformDependencyKind kind)
{
    for (uint32_t i = 0; i < entry->PlanCount; i++) {
        if (entry->Plan[i].Kind == kind) {
            return &entry->Plan[i];
        }
    }
    return NULL;
}

// Enables the clock controller of the mailbox with the clock routes of
// modules/platform/rpi-firmware/rpi-firmware.yaml, and a fourth route when
// extraClock is not UINT32_MAX.
static oserr_t
__ConsoleEnableRoutes(struct PlatformEntry* mailbox, uint32_t extraClock)
{
    const uint32_t routes[][2] = { { 51, 12 }, { 19, 2 }, { 20, 4 } };

    memset(&g_manifest, 0, sizeof(g_manifest));
    g_manifest.CompatibleCount = 2;
    strcpy(g_manifest.Compatibles[0], "raspberrypi,firmware-gpio");
    strcpy(g_manifest.Compatibles[1], "raspberrypi,firmware-clocks");
    for (uint32_t i = 0; i < 3; i++) {
        strcpy(g_manifest.ClockRoutes[i].Compatible, "brcm,bcm2711-cprman");
        g_manifest.ClockRoutes[i].Clock = routes[i][0];
        g_manifest.ClockRoutes[i].ControllerClock = routes[i][1];
    }
    g_manifest.ClockRouteCount = 3;
    if (extraClock != UINT32_MAX) {
        strcpy(g_manifest.ClockRoutes[3].Compatible, "brcm,bcm2711-cprman");
        g_manifest.ClockRoutes[3].Clock = extraClock;
        g_manifest.ClockRoutes[3].ControllerClock = 9;
        g_manifest.ClockRouteCount = 4;
    }
    return __ControllerRequest(mailbox, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_CLOCK);
}

// Raspberry Pi 4: the PL011 at serial@7e201000 names cprman clocks 19 and 20
// and two pin states, uart0_pins and bt_pins. The firmware driver's manifest
// routes all three cprman clocks it uses to firmware clocks, through the one
// owner of the cprman node. The pin states of the board tree put the port on
// GPIO 32 and 33, for the Bluetooth chip, and need a driver. The disable-bt
// overlay empties both, which this case does in place, and then the BCM2711
// pin owner keeps them.
static void
__ConsolePi4(struct PlatformBus* bus)
{
    struct PlatformEntry*         uart = __FindCompatible(bus, "arm,pl011");
    struct PlatformEntry*         mailbox = __FindCompatible(bus, "brcm,bcm2835-mbox");
    struct FdtPlatformDependency* pins;
    struct FdtPlatformDependency  clock;
    struct FdtResources*          state;
    struct FdtResources           saved;
    struct FdtResources*          second;
    struct FdtResources           savedSecond;
    const uint8_t                 phandle[] = { 0, 0, 0, 9 };
    const uint8_t                 gpio14[] = { 0, 0, 0, 14 };
    struct FdtProperty            empty[] = {
        { "brcm,pins", NULL, 0 },
        { "brcm,function", NULL, 0 },
        { "brcm,pull", NULL, 0 },
        { "phandle", phandle, 4 }
    };

    CHECK(uart != NULL && mailbox != NULL && uart->Consumer.Binding == DmConsumerBindingWaiting);
    CHECK(uart->PlanCount == 4 && uart->Plan[3].Kind == FdtPlatformPins);
    pins = __ConsolePlanEntry(uart, FdtPlatformPins);
    CHECK(pins != NULL && pins->ArgumentCount == 1);
    second = (struct FdtResources*)FdtTreeNode(bus->Tree, uart->Plan[3].Arguments[0]);
    CHECK(second != NULL);
    savedSecond = *second;
    CHECK(FdtBcm2711IsPinController(FdtTreeNode(bus->Tree, pins->NodeOffset)));
    state = (struct FdtResources*)FdtTreeNode(bus->Tree, pins->Arguments[0]);
    CHECK(state != NULL);
    saved = *state;

    // The board tree's state lists GPIO 32 and 33. The pin owner refuses it.
    CHECK(FdtBcm2711CheckKeptPinState(bus->Tree, pins->Arguments[0]) == OS_ENOTSUPPORTED);
    CHECK(PlatformDependencyFindOwner(bus, pins) == NULL);
    CHECK(FdtBcm2711CheckKeptPinState(bus->Tree, UINT32_MAX) == OS_ENOENT);

    // The state as disable-bt leaves it: every list is empty. It is kept.
    state->View.Properties = empty;
    state->View.PropertyCount = 4;
    CHECK(FdtBcm2711CheckKeptPinState(bus->Tree, pins->Arguments[0]) == OS_EOK);
    CHECK(PlatformDependencyFindOwner(bus, pins) != NULL);

    // One pin, a property of the generic binding or a malformed node still
    // need a driver.
    empty[0].Value = gpio14;
    empty[0].Length = 4;
    CHECK(FdtBcm2711CheckKeptPinState(bus->Tree, pins->Arguments[0]) == OS_ENOTSUPPORTED);
    empty[0] = (struct FdtProperty) { "function", NULL, 0 };
    CHECK(FdtBcm2711CheckKeptPinState(bus->Tree, pins->Arguments[0]) == OS_ENOTSUPPORTED);
    empty[0] = (struct FdtProperty) { "brcm,pins", NULL, 0 };
    state->Malformed = 1;
    CHECK(FdtBcm2711CheckKeptPinState(bus->Tree, pins->Arguments[0]) == OS_EINVALPARAMS);
    state->Malformed = 0;

    // A state of another controller is never kept by this owner. The BCM2712
    // rule refuses it, as it lists no "pins".
    CHECK(FdtBcm2712CheckKeptPinState(bus->Tree, pins->Arguments[0]) != OS_EOK);

    // Two routes for the same cprman clock are refused, and nothing is
    // registered.
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    CHECK(__ConsoleEnableRoutes(mailbox, 19) == OS_EINVALPARAMS);
    CHECK(mailbox->Controller == NULL);

    // Three routes name the cprman node, which gets one owner. It handles the
    // three routed clocks and no other.
    __ControllerJobsReset();
    CHECK(__ConsoleEnableRoutes(mailbox, UINT32_MAX) == OS_EOK);
    CHECK(mailbox->Controller->ClockNodeCount == 2);
    CHECK(mailbox->Controller->ClockNodes[1].RouteCount == 3);
    clock = *__ConsolePlanEntry(uart, FdtPlatformClock);
    CHECK(clock.Arguments[0] == 19 && PlatformDependencyFindOwner(bus, &clock) != NULL);
    clock.Arguments[0] = 20;
    CHECK(PlatformDependencyFindOwner(bus, &clock) != NULL);
    clock.Arguments[0] = 51;
    CHECK(PlatformDependencyFindOwner(bus, &clock) != NULL);
    clock.Arguments[0] = 18;
    CHECK(PlatformDependencyFindOwner(bus, &clock) == NULL);
    __ControllerJobsRun();

    // The second state is emptied by the overlay as well.
    second->View.Properties = empty;
    second->View.PropertyCount = 4;

    // The firmware left the UART clock (firmware clock 2) running, and the
    // core clock (4) is found stopped here. DevicePrepare starts only the
    // core clock. DeviceStop stops it again and leaves the UART clock running,
    // so the kernel finds its port clocked when it gets it back.
    memset(g_fakeController.Clocks, 0, sizeof(g_fakeController.Clocks));
    g_fakeController.Clocks[2] = 1;
    CHECK(__Stage(uart, DevicePrepare) == OS_EOK);
    CHECK(g_fakeController.Clocks[2] == 1 && g_fakeController.Clocks[4] == 1);
    CHECK(__Stage(uart, DeviceStop) == OS_EOK);
    CHECK(g_fakeController.Clocks[2] == 1 && g_fakeController.Clocks[4] == 0);

    *state = saved;
    *second = savedSecond;
    CHECK(__ControllerRequest(mailbox, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(mailbox->Controller == NULL && __Stage(mailbox, DeviceStop) == OS_EOK);
    memset(&g_manifest, 0, sizeof(g_manifest));
    memset(g_fakeController.Clocks, 0, sizeof(g_fakeController.Clocks));
}

// The firmware's console node of the synthetic tree, serial@1000, sits at CPU
// address 0x100001000 behind the soc ranges. The bus publishes it only when
// the kernel reports that address as its serial port, and marks it then.
static void
__ConsoleNodePublished(struct FdtTree* tree)
{
    struct PlatformBus*   bus;
    struct PlatformEntry* port;

    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    CHECK(__FindCompatible(bus, "arm,pl011") == NULL);
    CHECK(PlatformBusDestroy(bus) == OS_EOK);

    __ConsoleReset(OS_EOK, 0x100001000ULL);
    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    port = __FindCompatible(bus, "arm,pl011");
    CHECK(port != NULL && port->Console == PlatformConsoleWithKernel);
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    __ConsoleReset(OS_EOK, 0);
}
