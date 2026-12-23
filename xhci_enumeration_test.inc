// Uses the production port scanner and context builder from xhci_dma_test.c.
oserr_t
UsbEventPort(
    _In_ uuid_t  device,
    _In_ uint8_t port)
{
    CHECK(device == 123 && port < 4);
    g_portEvents[port]++;
    return OS_EOK;
}

// A USB 3 root port in a link state, connected and powered.
#define TEST_PORT_LINK(state) (XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CONNECTED | ((reg32_t)(state) << 5))
// Every change bit of the port register the driver has to clear, written
// out by its position: connect 17, enable 18, warm reset 19, reset 21, link
// state 22 and config error 23. The link states are written out as well:
// 6 is Inactive and 10 is Compliance Mode.
#define TEST_PORT_CHANGES    0x00EE0000U
#define TEST_LINK_INACTIVE   6
#define TEST_LINK_COMPLIANCE 10

// Starts a case of the warm reset tests: no reset was written, no sleep was
// counted, and resets go well and end at once.
static void
__WarmResetCase(void)
{
    memset(g_portResetWrites, 0, sizeof(g_portResetWrites));
    memset(g_portWarmResetWrites, 0, sizeof(g_portWarmResetWrites));
    memset(&g_portWarmReset, 0, sizeof(g_portWarmReset));
    g_portResetLeaves = 0;
    g_portWarmResetRunning = -1;
    g_portSleeps = 0;
    g_portFirstSleepNanoseconds = 0;
}

// The warm reset of a root port whose link has failed.
static void
__TestWarmReset(
    _In_ XhciController_t*    controller,
    _In_ XhciPortRegisters_t* ports)
{
    static const unsigned int soundStates[] = { 0, 1, 2, 3, 4, 5, 7, 8, 9, 11, 15 };
    unsigned int              i;

    g_portScanController = controller;

    // A link in the Inactive state, and one in Compliance Mode: a reset
    // over the link would do nothing, so Warm Port Reset is written and
    // Port Reset is not. The driver gives the reset 50 ms before its first
    // look. The reset change, the warm reset change and the link change are
    // cleared afterwards.
    __WarmResetCase();
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE) | XHCI_PORT_STATUS_LINK_CHANGE;
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK);
    CHECK(g_portWarmResetWrites[2] == 1 && g_portResetWrites[2] == 0);
    CHECK(g_portSleeps == 1 && g_portFirstSleepNanoseconds == 50 * NSEC_PER_MSEC);
    CHECK((ports[2].StatusControl & TEST_PORT_CHANGES) == 0);
    CHECK((ports[2].StatusControl & XHCI_PORT_STATUS_ENABLED) && XHCI_PORT_STATUS_LINK_STATE(ports[2].StatusControl) == 0);
    __WarmResetCase();
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_COMPLIANCE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK);
    CHECK(g_portWarmResetWrites[2] == 1 && g_portResetWrites[2] == 0);
    CHECK((ports[2].StatusControl & TEST_PORT_CHANGES) == 0);

    // Every other link state gets the reset over the link, also on a port
    // with a SuperSpeed device (speed 4), and no warm reset follows.
    for (i = 0; i < sizeof(soundStates) / sizeof(soundStates[0]); i++) {
        __WarmResetCase();
        ports[2].StatusControl = TEST_PORT_LINK(soundStates[i]) | (4 << 10);
        CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK);
        CHECK(g_portResetWrites[2] == 1 && g_portWarmResetWrites[2] == 0 && g_portSleeps == 0);
    }

    // A warm reset that takes its time: Port Reset reads 1 for 30 sleeps.
    __WarmResetCase();
    g_portWarmReset.EndSleeps = 30;
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK && g_portSleeps == 30);
    CHECK(g_portWarmResetWrites[2] == 1 && (ports[2].StatusControl & XHCI_PORT_STATUS_ENABLED));

    // A controller that shows the reset late: Port Reset still reads 0
    // right after the write. The first wait keeps the driver from taking
    // that for a reset that is done.
    __WarmResetCase();
    g_portWarmReset.StartSleeps = 1;
    g_portWarmReset.EndSleeps = 4;
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK && g_portSleeps == 4);
    CHECK(g_portWarmResetWrites[2] == 1 && (ports[2].StatusControl & XHCI_PORT_STATUS_ENABLED));

    // The port scan of the interrupt path runs when the reset ends and
    // clears the warm reset change before the reset code reads the port.
    // The reset still ends well, as it does not wait for that bit.
    __WarmResetCase();
    g_portWarmReset.EndSleeps = 3;
    g_portWarmReset.ScanAtEnd = true;
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK && g_portSleeps == 3);
    CHECK((ports[2].StatusControl & TEST_PORT_CHANGES) == 0);

    // The warm reset did not help: the link is Inactive again. The reset
    // fails, no second warm reset follows, and the changes are cleared.
    __WarmResetCase();
    g_portWarmReset.Leaves = (reg32_t)TEST_LINK_INACTIVE << 5;
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EUNKNOWN && g_portWarmResetWrites[2] == 1);
    CHECK((ports[2].StatusControl & TEST_PORT_CHANGES) == 0);

    // The warm reset ends with the link up and the port disabled (the link
    // state is Polling, 7): the reset fails like every reset that leaves
    // the port disabled.
    __WarmResetCase();
    g_portWarmReset.Leaves = (reg32_t)7 << 5;
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EUNKNOWN && g_portWarmResetWrites[2] == 1);

    // The warm reset never ends: a timeout after the first wait and 250
    // more looks, and nothing else is written to the port.
    __WarmResetCase();
    g_portWarmReset.Hangs = true;
    ports[2].StatusControl = TEST_PORT_LINK(TEST_LINK_INACTIVE);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_ETIMEOUT);
    CHECK(g_portWarmResetWrites[2] == 1 && g_portResetWrites[2] == 0 && g_portSleeps == 251);
    CHECK(ports[2].StatusControl & XHCI_PORT_STATUS_RESET);

    // A reset over the link that leaves the link failed is followed by one
    // warm reset, which brings the port back.
    __WarmResetCase();
    g_portResetLeaves = (reg32_t)TEST_LINK_INACTIVE << 5;
    ports[2].StatusControl = TEST_PORT_LINK(0) | (4 << 10);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EOK);
    CHECK(g_portResetWrites[2] == 1 && g_portWarmResetWrites[2] == 1);
    CHECK((ports[2].StatusControl & XHCI_PORT_STATUS_ENABLED) != 0 &&
          (ports[2].StatusControl & TEST_PORT_CHANGES) == 0);

    // The same, and the warm reset does not help either: one reset of each
    // kind and no more.
    __WarmResetCase();
    g_portResetLeaves = (reg32_t)TEST_LINK_COMPLIANCE << 5;
    g_portWarmReset.Leaves = (reg32_t)TEST_LINK_COMPLIANCE << 5;
    ports[2].StatusControl = TEST_PORT_LINK(0) | (4 << 10);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_EUNKNOWN);
    CHECK(g_portResetWrites[2] == 1 && g_portWarmResetWrites[2] == 1);

    // An empty port is not reset, whatever its link says.
    __WarmResetCase();
    ports[2].StatusControl = XHCI_PORT_STATUS_POWER | ((reg32_t)TEST_LINK_INACTIVE << 5);
    CHECK(HCIPortReset(&controller->Base, 2) == OS_ENOENT);
    CHECK(g_portWarmResetWrites[2] == 0 && g_portResetWrites[2] == 0);

    // A warm reset change that the controller raised on its own is cleared
    // by the port scan like every other change, and is no port event. A
    // change that stays set would keep the controller from reporting the
    // next one.
    memset(g_portEvents, 0, sizeof(g_portEvents));
    ports[2].StatusControl = TEST_PORT_LINK(0) | XHCI_PORT_STATUS_ENABLED | MODEL_PORT_WARM_RESET_CHANGE;
    XhciPortScan(controller, false);
    CHECK((ports[2].StatusControl & MODEL_PORT_WARM_RESET_CHANGE) == 0 && g_portEvents[2] == 0);
    __WarmResetCase();
    g_portScanController = NULL;
    puts("xHCI root ports: warm reset for a failed link, one after a reset that left the link failed, "
         "its end taken from Port Reset, a reset that never ends times out passed");
}

static void
__TestStartupPorts(void)
{
    Device_t            device = { .Id = 123 };
    XhciController_t    controller = { .Base = { .Device = &device, .PortCount = 3 } };
    XhciPortRegisters_t ports[3] = { 0 };

    controller.Ports = ports;
    g_ports = ports;
    g_portCount = 3;
    ports[0].StatusControl = XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CONNECTED;
    ports[1].StatusControl = ports[0].StatusControl | XHCI_PORT_STATUS_CONNECT_CHANGE;
    ports[2].StatusControl = XHCI_PORT_STATUS_POWER;
    XhciPortScan(&controller, true);
    CHECK(g_portEvents[0] == 1 && g_portEvents[1] == 1 && g_portEvents[2] == 0);
    CHECK(ports[1].StatusControl == ports[0].StatusControl);
    XhciPortScan(&controller, false);
    CHECK(g_portEvents[0] == 1 && g_portEvents[1] == 1);

    ports[0].StatusControl |= XHCI_PORT_STATUS_RESET_CHANGE;
    ports[1].StatusControl = XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CONNECT_CHANGE;
    ports[2].StatusControl |= XHCI_PORT_STATUS_CONNECTED | XHCI_PORT_STATUS_CONNECT_CHANGE;
    XhciPortScan(&controller, false);
    CHECK(g_portEvents[0] == 1 && g_portEvents[1] == 2 && g_portEvents[2] == 1);
    XhciPortScan(&controller, false);
    CHECK(g_portEvents[1] == 2 && g_portEvents[2] == 1);

    // A link change arrives while port 2 is still in reset (PR reads 1). The
    // scan clears the change, but must not write PR back as 1: on a real
    // controller that starts the reset again.
    memset(g_portResetWrites, 0, sizeof(g_portResetWrites));
    ports[2].StatusControl = XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CONNECTED |
        XHCI_PORT_STATUS_RESET | XHCI_PORT_STATUS_LINK_CHANGE;
    XhciPortScan(&controller, false);
    CHECK(g_portResetWrites[2] == 0);
    CHECK((ports[2].StatusControl & XHCI_PORT_STATUS_LINK_CHANGE) == 0);

    // HCIPortReset starts exactly one reset and clears the changes it caused.
    ports[2].StatusControl = XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CONNECTED;
    CHECK(HCIPortReset(&controller.Base, 2) == OS_EOK);
    CHECK(g_portResetWrites[2] == 1);
    CHECK((ports[2].StatusControl & XHCI_PORT_STATUS_CHANGE_BITS) == 0);
    CHECK(ports[2].StatusControl & XHCI_PORT_STATUS_ENABLED);
    __TestWarmReset(&controller, ports);
    g_ports = NULL;
    g_portCount = 0;
}

static void
__CheckHubRoute(
    _InOut_ XhciController_t* controller,
    _In_    uint8_t           hub,
    _In_    uint8_t           port,
    _In_    oserr_t           expectedStatus,
    _In_    uint32_t          expectedRoute,
    _In_    uint8_t           expectedRoot)
{
    UsbManagerTransfer_t transfer = { .Address = { .HubAddress = hub, .PortAddress = port } };
    XhciEndpoint_t       endpoint = { 0 };
    XhciDevice_t*        device = NULL;

    CHECK(XhciDeviceEnsure(controller, &transfer, &endpoint, &device) == expectedStatus);
    if (expectedStatus == OS_EINCOMPLETE) {
        CHECK(device->RouteString == expectedRoute && device->RootPort == expectedRoot);
        CHECK(__DestroyDevice(controller, device) == OS_EOK);
        XhciRingRelease(&controller->CommandRing, 1);
    } else {
        CHECK(device == NULL && endpoint.Device == NULL);
    }
}

static void
__TestHubRoutes(void)
{
    XhciController_t     controller = { .Base = { .DmaContext = (struct DMAContext*)42, .PortCount = 32 } };
    XhciDevice_t         hub = { .UsbAddress = 6, .RootPort = 3 };
    XhciDevice_t         branch = { .Parent = &hub, .PortAddress = 4, .Speed = USBSPEED_FULL };
    XhciEndpoint_t       endpoint = { 0 };
    XhciDevice_t         leaf = { .Parent = &branch, .PortAddress = 2, .DefaultEndpoint = &endpoint };
    UsbManagerTransfer_t transfer = { .Speed = USBSPEED_FULL, .MaxPacketSize = 8 };
    uint32_t            context[33 * 8] = { 0 };
    reg32_t             doorbell = 0;
    reg32_t*            slot;

    ELEMENT_INIT(&hub.Header, 0, &hub);
    list_append(&controller.Devices, &hub.Header);
    controller.Doorbells = &doorbell;
    controller.ContextSize = 32;
    CHECK(XhciRingInitialize((struct DMAContext*)42, &controller.CommandRing, 8) == OS_EOK);
    __CheckHubRoute(&controller, 6, 3, OS_EINCOMPLETE, 0x3, 3);
    hub.Depth = 1;
    hub.RouteString = 3;
    __CheckHubRoute(&controller, 6, 5, OS_EINCOMPLETE, 0x53, 3);
    hub.Depth = 4;
    hub.RouteString = 0x4321;
    __CheckHubRoute(&controller, 6, 5, OS_EINCOMPLETE, 0x54321, 3);
    hub.Depth = 5;
    __CheckHubRoute(&controller, 6, 5, OS_EINVALPARAMS, 0, 0);
    hub.Depth = 0;
    hub.RouteString = 0;
    __CheckHubRoute(&controller, 6, 32, OS_EINCOMPLETE, 0xf, 3);
    __CheckHubRoute(&controller, 6, 0, OS_EINVALPARAMS, 0, 0);
    __CheckHubRoute(&controller, 9, 1, OS_EINVALPARAMS, 0, 0);

    // An unaddressed peer must not become the parent of another root device.
    hub.UsbAddress = 0;
    __CheckHubRoute(&controller, 0, 20, OS_EINCOMPLETE, 0, 21);
    __CheckHubRoute(&controller, 0, 32, OS_EINVALPARAMS, 0, 0);

    // Full-speed descendants use the port on their high-speed TT ancestor.
    hub.Speed = USBSPEED_HIGH;
    hub.SlotId = 7;
    leaf.InputContext = (uint8_t*)context;
    __BuildAddressContext(&controller, &leaf, &transfer);
    slot = context + 8;
    CHECK(slot[2] == (XHCI_SLOT_CONTEXT_TT_HUB(7) | XHCI_SLOT_CONTEXT_TT_PORT(4)));
    leaf.Parent = &hub;
    __BuildAddressContext(&controller, &leaf, &transfer);
    CHECK(slot[2] == (XHCI_SLOT_CONTEXT_TT_HUB(7) | XHCI_SLOT_CONTEXT_TT_PORT(2)));
    CHECK(XhciRingDestroy(&controller.CommandRing) == OS_EOK && g_maps == 0);
}
