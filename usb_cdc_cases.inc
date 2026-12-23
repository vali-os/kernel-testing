// The cases of usb_cdc_test.c. See there for the fakes they run against.

// The ECM configuration of QEMU's usb-net device (hw/usb/dev-network.c), 80
// bytes: a control interface with header, union and Ethernet descriptor and
// an interrupt endpoint, and a data interface whose setting 1 has the bulk
// pair. It is a full-speed device with 64-byte packets.
static const uint8_t g_qemuEcm[] = {
    0x09, 0x02, 0x50, 0x00, 0x02, 0x01, 0x07, 0xc0, 0x32,
    0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x06, 0x00, 0x05,
    0x05, 0x24, 0x00, 0x10, 0x01,
    0x05, 0x24, 0x06, 0x00, 0x01,
    0x0d, 0x24, 0x0f, 0x03, 0x00, 0x00, 0x00, 0x00, 0xea, 0x05, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x81, 0x03, 0x10, 0x00, 0x20,
    0x09, 0x04, 0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00,
    0x09, 0x04, 0x01, 0x01, 0x02, 0x0a, 0x00, 0x00, 0x04,
    0x07, 0x05, 0x82, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00
};

// The ECM configuration of a Realtek RTL8153 at SuperSpeed, read from the
// adapter (docs/usb-ethernet-design.md, "The target adapter"), 98 bytes.
// Every endpoint is followed by its companion descriptor.
static const uint8_t g_rtl8153Ecm[] = {
    0x09, 0x02, 0x62, 0x00, 0x02, 0x02, 0x00, 0xa0, 0x24,
    0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x06, 0x00, 0x05,
    0x05, 0x24, 0x00, 0x10, 0x01,
    0x05, 0x24, 0x06, 0x00, 0x01,
    0x0d, 0x24, 0x0f, 0x03, 0x00, 0x00, 0x00, 0x00, 0xea, 0x05, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x83, 0x03, 0x10, 0x00, 0x08,
    0x06, 0x30, 0x00, 0x00, 0x08, 0x00,
    0x09, 0x04, 0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00,
    0x09, 0x04, 0x01, 0x01, 0x02, 0x0a, 0x00, 0x00, 0x04,
    0x07, 0x05, 0x81, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x03, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x02, 0x02, 0x00, 0x04, 0x00,
    0x06, 0x30, 0x03, 0x00, 0x00, 0x00
};

// Offsets into g_qemuEcm that the cases change.
#define QEMU_CONTROL_SUBCLASS 15
#define QEMU_UNION            23
#define QEMU_ETHERNET         28
#define QEMU_INTERRUPT        41
#define QEMU_DATA_IDLE        48
#define QEMU_DATA             57
#define QEMU_BULK_IN          66
#define QEMU_BULK_OUT         73

// A copy of QEMU's configuration that a case may change.
static uint8_t g_bytes[128];

static enum UsbCdcDescriptorResult
__ParseCopy(
    _In_  size_t                    length,
    _Out_ struct UsbCdcDescription* description)
{
    // The bytes are handed over in an allocation of their exact size, so the
    // address sanitizer sees a read past them.
    uint8_t*                    exact = malloc(length ? length : 1);
    enum UsbCdcDescriptorResult result;

    CHECK(exact != NULL);
    memcpy(exact, g_bytes, length);
    result = UsbCdcDescriptorsParse(exact, length, description);
    free(exact);
    return result;
}

static void
__TestDescriptors(void)
{
    struct UsbCdcDescription description;
    struct UsbCdcDescription empty = { 0 };
    size_t                   length = sizeof(g_qemuEcm);
    size_t                   i;

    // QEMU's adapter.
    CHECK(UsbCdcDescriptorsParse(g_qemuEcm, length, &description) == USBCDC_DESCRIPTORS_OK);
    CHECK(description.ControlInterface == 0 && description.DataInterface == 1 && description.DataSetting == 1);
    CHECK(description.MacString == 3 && description.MaxSegmentSize == 1514);
    CHECK(description.BulkIn.Address == 0x82 && description.BulkIn.MaxPacketSize == 64);
    CHECK(description.BulkOut.Address == 0x02 && description.BulkOut.MaxPacketSize == 64);
    CHECK(description.BulkIn.MaxBurst == 0 && description.BulkOut.MaxBurst == 0);
    CHECK(description.Interrupt.Address == 0x81 && description.Interrupt.MaxPacketSize == 16);
    CHECK(description.Interrupt.Interval == 32 && description.Interrupt.Attributes == 3);

    // The RTL8153: the burst size comes from the companion of each endpoint.
    CHECK(UsbCdcDescriptorsParse(g_rtl8153Ecm, sizeof(g_rtl8153Ecm), &description) == USBCDC_DESCRIPTORS_OK);
    CHECK(description.ControlInterface == 0 && description.DataInterface == 1 && description.DataSetting == 1);
    CHECK(description.BulkIn.Address == 0x81 && description.BulkIn.MaxPacketSize == 1024);
    CHECK(description.BulkOut.Address == 0x02 && description.BulkOut.MaxPacketSize == 1024);
    CHECK(description.BulkIn.MaxBurst == 3 && description.BulkOut.MaxBurst == 3);
    CHECK(description.Interrupt.Address == 0x83 && description.Interrupt.Interval == 8);
    CHECK(description.Interrupt.MaxBurst == 0 && description.MacString == 3);

    // Cut off after any number of bytes: never a read past the end, and
    // never an adapter before its last endpoint has been read whole.
    for (i = 0; i < length; i++) {
        memcpy(g_bytes, g_qemuEcm, length);
        CHECK(__ParseCopy(i, &description) != USBCDC_DESCRIPTORS_OK);
        CHECK(memcmp(&description, &empty, sizeof(empty)) == 0);
    }
    for (i = 0; i < sizeof(g_rtl8153Ecm); i++) {
        memcpy(g_bytes, g_rtl8153Ecm, sizeof(g_rtl8153Ecm));
        // The last six bytes are the companion of bulk OUT. Without them the
        // adapter is whole, with no burst on that endpoint.
        if (i >= sizeof(g_rtl8153Ecm) - 6) {
            CHECK(__ParseCopy(i, &description) == USBCDC_DESCRIPTORS_OK && description.BulkOut.MaxBurst == 0);
        } else {
            CHECK(__ParseCopy(i, &description) != USBCDC_DESCRIPTORS_OK);
        }
    }

    // A serial adapter: the CDC class with another subclass.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_CONTROL_SUBCLASS] = 0x02;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_CONTROL);

    // No union descriptor, one that is too short, and one that names the
    // control interface as its own data interface.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_UNION + 2] = 0x01;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_UNION);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_UNION + 4] = 0x00;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_UNION);
    memcpy(g_bytes, g_qemuEcm, QEMU_UNION);
    g_bytes[QEMU_UNION] = 0x04;
    g_bytes[QEMU_UNION + 1] = 0x24;
    g_bytes[QEMU_UNION + 2] = 0x06;
    g_bytes[QEMU_UNION + 3] = 0x00;
    memcpy(&g_bytes[QEMU_UNION + 4], &g_qemuEcm[QEMU_ETHERNET], length - QEMU_ETHERNET);
    CHECK(__ParseCopy(length - 1, &description) == USBCDC_DESCRIPTORS_NO_UNION);

    // The union descriptor names an interface that is not there, or one
    // that is not a data interface.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_UNION + 4] = 0x05;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_DATA_IDLE + 5] = 0x08;
    g_bytes[QEMU_DATA + 5] = 0x08;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);

    // No Ethernet descriptor, one without a MAC string, and a segment size
    // below a full frame.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_ETHERNET + 2] = 0x01;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_ETHERNET);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_ETHERNET + 3] = 0x00;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_ETHERNET);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_ETHERNET + 8] = 0xe9;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_SMALL_SEGMENT);
    // An Ethernet descriptor that ends before its segment size: the bytes
    // behind it belong to the next descriptor and must not be read as its own.
    memcpy(g_bytes, g_qemuEcm, QEMU_ETHERNET + 9);
    g_bytes[QEMU_ETHERNET] = 0x09;
    memcpy(&g_bytes[QEMU_ETHERNET + 9], &g_qemuEcm[QEMU_INTERRUPT], length - QEMU_INTERRUPT);
    CHECK(__ParseCopy(length - 4, &description) == USBCDC_DESCRIPTORS_NO_ETHERNET);

    // A data interface without a bulk IN endpoint: two bulk OUT endpoints,
    // an interrupt endpoint in its place, and an endpoint without a size.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_BULK_IN + 2] = 0x03;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_BULK_IN + 3] = 0x03;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_BULK_OUT + 4] = 0x00;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_BULK_OUT + 2] = 0x00;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);
    // Endpoint number 0 is the control endpoint, also with the IN bit set.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_BULK_IN + 2] = 0x80;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);

    // An interface descriptor and an endpoint descriptor of four bytes at
    // the very end: their missing fields must not be read.
    memcpy(g_bytes, g_qemuEcm, 9);
    g_bytes[9] = 0x04;
    g_bytes[10] = 0x04;
    g_bytes[11] = 0x00;
    g_bytes[12] = 0x00;
    CHECK(__ParseCopy(13, &description) == USBCDC_DESCRIPTORS_NO_CONTROL);
    memcpy(g_bytes, g_qemuEcm, QEMU_BULK_OUT);
    g_bytes[QEMU_BULK_OUT] = 0x04;
    g_bytes[QEMU_BULK_OUT + 1] = 0x05;
    g_bytes[QEMU_BULK_OUT + 2] = 0x02;
    g_bytes[QEMU_BULK_OUT + 3] = 0x02;
    CHECK(__ParseCopy(QEMU_BULK_OUT + 4, &description) == USBCDC_DESCRIPTORS_NO_DATA);

    // The interrupt endpoint is optional. One of another type or direction
    // is not taken for it.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_INTERRUPT + 3] = 0x02;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_OK && description.Interrupt.Address == 0);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_INTERRUPT + 2] = 0x01;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_OK && description.Interrupt.Address == 0);

    // An adapter whose only data setting has the endpoints: setting 0.
    memcpy(g_bytes, g_qemuEcm, QEMU_DATA_IDLE);
    memcpy(&g_bytes[QEMU_DATA_IDLE], &g_qemuEcm[QEMU_DATA], length - QEMU_DATA);
    g_bytes[QEMU_DATA_IDLE + 3] = 0x00;
    CHECK(__ParseCopy(length - 9, &description) == USBCDC_DESCRIPTORS_OK);
    CHECK(description.DataSetting == 0 && description.BulkIn.Address == 0x82 && description.BulkOut.Address == 0x02);

    // A descriptor whose length runs past the end, and one of length zero,
    // end the walk. What came before them counts.
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_BULK_OUT] = 0x08;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);
    memcpy(g_bytes, g_qemuEcm, length);
    g_bytes[QEMU_DATA_IDLE] = 0x00;
    CHECK(__ParseCopy(length, &description) == USBCDC_DESCRIPTORS_NO_DATA);

    for (i = USBCDC_DESCRIPTORS_OK; i <= USBCDC_DESCRIPTORS_NO_DATA; i++) {
        CHECK(strlen(UsbCdcDescriptorsResultText((enum UsbCdcDescriptorResult)i)) > 10);
    }
    puts("USB CDC descriptors: QEMU's and the RTL8153's adapter are read, broken and cut-off input is refused "
         "without a read past its end passed");
}

static void
__TestMacAddress(void)
{
    static const uint8_t expected[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    static const char*   refused[] = {
        "", "52540012345", "5254001234567", "52540012345g", "52:54:00:12:34:56",
        "000000000000", "015400123456", "ff5400123456", " 52540012345"
    };
    uint8_t mac[6];
    size_t  i;

    CHECK(UsbCdcDescriptorsParseMac("525400123456", mac) == OS_EOK && memcmp(mac, expected, 6) == 0);
    CHECK(UsbCdcDescriptorsParseMac("AaBbCcDdEeF0", mac) == OS_EOK);
    CHECK(mac[0] == 0xaa && mac[1] == 0xbb && mac[2] == 0xcc && mac[3] == 0xdd && mac[4] == 0xee && mac[5] == 0xf0);
    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        // Each text is in an allocation of its own size, so a read past its
        // end is seen.
        char* exact = strdup(refused[i]);

        CHECK(exact != NULL);
        memset(mac, 0x77, sizeof(mac));
        CHECK(UsbCdcDescriptorsParseMac(exact, mac) == OS_EINVALPARAMS);
        CHECK(mac[0] == 0x77 && mac[5] == 0x77);
        free(exact);
    }
    puts("USB CDC descriptors: the MAC string must be 12 hex digits of a single, nonzero address passed");
}

static void
__TestEcmRules(void)
{
    uint32_t frameLength = 99;

    // A short frame is filled up to 60 bytes. A length that is a multiple
    // of the packet size gets one byte more, so the transfer ends with a
    // packet that is not full.
    CHECK(UsbCdcEcmTransmitLength(14, 64) == 60);
    CHECK(UsbCdcEcmTransmitLength(59, 64) == 60);
    CHECK(UsbCdcEcmTransmitLength(60, 64) == 60);
    CHECK(UsbCdcEcmTransmitLength(63, 64) == 63);
    CHECK(UsbCdcEcmTransmitLength(64, 64) == 65);
    CHECK(UsbCdcEcmTransmitLength(65, 64) == 65);
    CHECK(UsbCdcEcmTransmitLength(1472, 64) == 1473);
    CHECK(UsbCdcEcmTransmitLength(1514, 64) == 1514);
    CHECK(UsbCdcEcmTransmitLength(64, 512) == 64);
    CHECK(UsbCdcEcmTransmitLength(512, 512) == 513);
    CHECK(UsbCdcEcmTransmitLength(1024, 512) == 1025);
    CHECK(UsbCdcEcmTransmitLength(512, 1024) == 512);
    CHECK(UsbCdcEcmTransmitLength(1024, 1024) == 1025);
    CHECK(UsbCdcEcmTransmitLength(1514, 1024) == 1514);

    // A receive transfer of no bytes is the empty packet behind a frame of
    // a full last packet. Anything below a header or above a frame is no
    // frame.
    CHECK(g_usbCdcEcmFraming.CompleteRx(0, &frameLength) == USBCDC_RECEIVE_NOTHING && frameLength == 0);
    CHECK(g_usbCdcEcmFraming.CompleteRx(1, &frameLength) == USBCDC_RECEIVE_ERROR && frameLength == 0);
    CHECK(g_usbCdcEcmFraming.CompleteRx(13, &frameLength) == USBCDC_RECEIVE_ERROR);
    CHECK(g_usbCdcEcmFraming.CompleteRx(14, &frameLength) == USBCDC_RECEIVE_FRAME && frameLength == 14);
    CHECK(g_usbCdcEcmFraming.CompleteRx(1514, &frameLength) == USBCDC_RECEIVE_FRAME && frameLength == 1514);
    CHECK(g_usbCdcEcmFraming.CompleteRx(1515, &frameLength) == USBCDC_RECEIVE_ERROR && frameLength == 0);
    CHECK(g_usbCdcEcmFraming.CompleteRx(1536, &frameLength) == USBCDC_RECEIVE_ERROR);
    CHECK(g_usbCdcEcmFraming.Tailroom == 22 && USBCDC_ECM_RECEIVE_LENGTH % 64 == 0);
    puts("USB CDC ECM: short frames padded to 60 bytes, one byte more at a multiple of the packet size, "
         "receive lengths 0, 13, 14, 1514 and 1515 judged passed");
}

static void
__TestNotifications(void)
{
    static const uint8_t connected[8]    = { 0xa1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t disconnected[8] = { 0xa1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    // 1000000000 bits per second down, 100000000 up.
    static const uint8_t speed[16] = {
        0xa1, 0x2a, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0xca, 0x9a, 0x3b, 0x00, 0xe1, 0xf5, 0x05
    };
    struct UsbCdcNotification notification;
    uint8_t                   bytes[16];

    UsbCdcNotificationParse(connected, 8, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_CONNECTION && notification.Connected);
    UsbCdcNotificationParse(disconnected, 8, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_CONNECTION && !notification.Connected);
    UsbCdcNotificationParse(speed, 16, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_SPEED && notification.BitRate == 1000000000);

    // Too short for its header, or for the rates it announces.
    UsbCdcNotificationParse(connected, 7, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_OTHER);
    UsbCdcNotificationParse(speed, 15, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_OTHER);
    UsbCdcNotificationParse(speed, 8, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_OTHER && notification.BitRate == 0);

    // Not a class notification of an interface, another code, and a speed
    // change that says it has fewer than 8 bytes of data.
    memcpy(bytes, connected, 8);
    bytes[0] = 0x21;
    UsbCdcNotificationParse(bytes, 8, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_OTHER);
    memcpy(bytes, connected, 8);
    bytes[1] = 0x01;
    UsbCdcNotificationParse(bytes, 8, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_OTHER);
    memcpy(bytes, speed, 16);
    bytes[6] = 0x07;
    UsbCdcNotificationParse(bytes, 16, &notification);
    CHECK(notification.Kind == USBCDC_NOTIFICATION_OTHER);
    puts("USB CDC notifications: connection and speed change are read, short and foreign packets are skipped passed");
}

// ---------------------------------------------------------------------------
// The fixture: one adapter from its registration to the unload of the module.
// ---------------------------------------------------------------------------
static const uint8_t g_reportConnected[16]    = { 0xa1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t g_reportDisconnected[16] = { 0xa1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

static UsbCdcAdapter_t*
__Adapter(void)
{
    CHECK(g_ethernet.Device != NULL);
    return g_ethernet.Device->Controller;
}

static const struct EthernetOperations*
__Operations(void)
{
    return g_ethernet.Device->Operations;
}

// Puts every fake back to its start and describes QEMU's adapter.
static void
__Reset(void)
{
    free(g_host.Buffer);
    memset(&g_host, 0, sizeof(g_host));
    memset(&g_ethernet, 0, sizeof(g_ethernet));
    memset(g_rxSlots, 0, sizeof(g_rxSlots));
    memset(g_txSlots, 0, sizeof(g_txSlots));
    memset(g_rxMemory, 0xff, sizeof(g_rxMemory));
    memset(g_txMemory, 0xff, sizeof(g_txMemory));
    g_logText[0] = '\0';
    g_warnings = 0;
    g_errors = 0;
    g_workerWakes = 0;
    g_workerWaits = 0;
    g_jobSleeps = 0;
    g_subscriptions = 0;
    g_protocolEvents = 0;
    g_failSubscribe = false;
    g_failDeadline = false;
    g_poolCleanups = 0;
    g_nowUs = 7600000;
    g_clockReads = 0;
    g_failClock = false;

    g_host.NextPipeId = 1;
    g_host.In.SlotLimit = 63;
    g_host.Out.SlotLimit = 63;
    g_host.Configuration = g_qemuEcm;
    g_host.ConfigurationLength = sizeof(g_qemuEcm);
    g_host.MacText = "525400123456";
    for (uint32_t i = 0; i < TEST_RX_SLOTS; i++) {
        g_rxSlots[i] = (struct EthernetSlot) { .Receive = true, .Index = i };
    }
    for (uint32_t i = 0; i < TEST_TX_SLOTS; i++) {
        g_txSlots[i] = (struct EthernetSlot) { .Index = i };
    }
}

// The device manager hands a USB device to the driver.
static void
__RegisterDevice(
    _In_ enum USBSpeed speed,
    _In_ uint8_t       contentType)
{
    struct gracht_message message = { .client = 9 };
    struct sys_device     description = { .content_type = contentType };

    description.content.usb = (struct sys_device_usb) {
        .id = TEST_DEVICE_ID,
        .parent_id = 3,
        .identification = {
            .vendor_id = 0x0525, .product_id = 0xa4a2, .class = 0xCABB, .subclass = 0x20000,
            .description = (char*)"Communications device", .manufacturer = (char*)"QEMU",
            .product = (char*)"usb-net", .revision = (char*)"1", .serial = (char*)"1"
        },
        .controller_device_id = 12,
        .controller_driver_id = 13,
        .port_address = 4,
        .device_address = 1,
        .configuration_index = 1,
        .device_mps = 64,
        .speed = (uint8_t)speed
    };
    ctt_driver_register_device_invocation(&message, &description);
    CHECK(g_ethernet.LockDepth == 0 && g_eventsLockDepth == 0);
}

// One pass of the worker job.
static void
__RunWorker(void)
{
    CHECK(g_worker != NULL);
    g_workerPasses = 1;
    g_worker(NULL, NULL);
    CHECK(g_ethernet.LockDepth == 0 && g_eventsLockDepth == 0);
}

// Loads the module and registers an adapter of the given speed. The first
// pass of the worker tells the client the link state.
static void
__Setup(
    _In_ enum USBSpeed speed)
{
    CHECK(OnLoad() == OS_EOK && g_usbhostEvents != NULL);
    __RegisterDevice(speed, SYS_DEVICE_CONTENT_USB);
    CHECK(g_ethernet.Device != NULL);
    __RunWorker();
}

// Unloads the module. Every adapter must be gone, with its periodic transfer
// taken back and its buffer freed.
static void
__Teardown(void)
{
    OnUnload();
    CHECK(g_ethernet.Device == NULL && g_host.Buffer == NULL);
    CHECK(!g_host.In.Open && !g_host.Out.Open);
    CHECK(g_ethernet.LockDepth == 0 && g_eventsLockDepth == 0 && g_poolCleanups == 1);
}

// The calls of the shared Ethernet code, made with the adapter lock held.
static oserr_t
__Prepare(void)
{
    oserr_t status;

    g_ethernet.LockDepth = 1;
    g_ethernet.QueuesPrepared = true;
    status = __Operations()->Prepare(g_ethernet.Device);
    g_ethernet.LockDepth = 0;
    return status;
}

static oserr_t
__Start(void)
{
    oserr_t status;

    g_ethernet.LockDepth = 1;
    status = __Operations()->Start(g_ethernet.Device);
    g_ethernet.LockDepth = 0;
    return status;
}

static oserr_t
__Stop(void)
{
    oserr_t status;

    g_ethernet.LockDepth = 1;
    status = __Operations()->Stop(g_ethernet.Device);
    g_ethernet.LockDepth = 0;
    if (status == OS_EOK) {
        g_ethernet.QueuesPrepared = false;
        g_ethernet.Faults = 0;
    }
    return status;
}

static void
__BatchEnd(void)
{
    g_ethernet.LockDepth = 1;
    __Operations()->BatchEnd(g_ethernet.Device);
    g_ethernet.LockDepth = 0;
}

// The client posts receive slots first to first + count - 1 in one batch.
static void
__PostReceive(
    _In_ uint32_t first,
    _In_ uint32_t count)
{
    g_ethernet.LockDepth = 1;
    for (uint32_t i = first; i < first + count; i++) {
        CHECK(__Operations()->Submit(g_ethernet.Device, &g_rxSlots[i]) == OS_EOK);
    }
    __Operations()->BatchEnd(g_ethernet.Device);
    g_ethernet.LockDepth = 0;
}

// The client hands over one frame. The batch is not ended.
static oserr_t
__Send(
    _In_ uint32_t slot,
    _In_ uint32_t length)
{
    oserr_t status;

    g_txSlots[slot].Length = length;
    g_ethernet.LockDepth = 1;
    status = __Operations()->Submit(g_ethernet.Device, &g_txSlots[slot]);
    g_ethernet.LockDepth = 0;
    return status;
}

// Takes a slot out of the list of the fake controller.
static void
__HostTake(
    _In_ struct HostPipe* pipe,
    _In_ uint32_t         slot)
{
    uint32_t i;

    CHECK(pipe->Queued[slot]);
    pipe->Queued[slot] = false;
    for (i = 0; pipe->Fifo[i] != slot; i++) {
        CHECK(i < pipe->FifoCount);
    }
    memmove(&pipe->Fifo[i], &pipe->Fifo[i + 1], (pipe->FifoCount - i - 1) * sizeof(pipe->Fifo[0]));
    pipe->FifoCount--;
}

// The event loop job hands a pipe_results event to the driver. The event
// handler may only store it: nothing reaches the client before the worker ran.
static void
__DeliverEvent(
    _In_ uint32_t                          pipeId,
    _In_ uint32_t                          round,
    _In_ const struct ctt_usb_pipe_result* results,
    _In_ uint32_t                          count)
{
    int completions = g_ethernet.Completions;
    int requests = g_host.In.RequestCount + g_host.Out.RequestCount;

    g_onEventLoop = true;
    g_usbhostEvents->pipe_results(GetGrachtClient(), NULL, pipeId, round, results, count);
    g_onEventLoop = false;
    CHECK(g_eventsLockDepth == 0 && g_ethernet.Completions == completions);
    CHECK(g_host.In.RequestCount + g_host.Out.RequestCount == requests);
}

// The controller finishes the given slots of a pipe, in the given order.
// length 0 stands for the length of the request, as for a sent frame.
static void
__Finish(
    _In_ struct HostPipe*                pipe,
    _In_ const uint32_t*                 slots,
    _In_ uint32_t                        count,
    _In_ oserr_t                         status,
    _In_ enum ctt_usb_transfer_status    result,
    _In_ uint32_t                        length)
{
    struct ctt_usb_pipe_result results[USB_PIPE_REQUESTS_MAX];

    CHECK(count <= USB_PIPE_REQUESTS_MAX);
    for (uint32_t i = 0; i < count; i++) {
        results[i] = (struct ctt_usb_pipe_result) {
            .slot = slots[i],
            .status = status,
            .result = result,
            .length = status != OS_EOK ? 0 : (length != 0 ? length : pipe->Requests[slots[i]].length)
        };
        __HostTake(pipe, slots[i]);
    }
    __DeliverEvent(pipe->Id, pipe->Round, results, count);
}

// The controller finishes the oldest slots of a pipe with success.
static void
__FinishOldest(
    _In_ struct HostPipe* pipe,
    _In_ uint32_t         count,
    _In_ uint32_t         length)
{
    uint32_t slots[USB_PIPE_REQUESTS_MAX];

    CHECK(count <= pipe->FifoCount && count <= USB_PIPE_REQUESTS_MAX);
    memcpy(slots, pipe->Fifo, count * sizeof(slots[0]));
    __Finish(pipe, slots, count, OS_EOK, CTT_USB_TRANSFER_STATUS_SUCCESS, length);
}

// The adapter sends a packet on its interrupt endpoint. The controller
// driver puts it at the given offset of the buffer and names that offset.
static void
__DeliverReport(
    _In_ const uint8_t*               report,
    _In_ size_t                       dataIndex,
    _In_ enum ctt_usb_transfer_status status)
{
    if (report != NULL) {
        memcpy(g_host.Buffer + dataIndex, report, 16);
    }
    g_onEventLoop = true;
    g_usbhostEvents->transfer_status(GetGrachtClient(), NULL, TEST_TRANSFER, status, dataIndex);
    g_onEventLoop = false;
    CHECK(g_eventsLockDepth == 0);
}

// Prepares and starts a run with receive slots 0 to count - 1 posted.
static void
__StartRun(
    _In_ uint32_t receiveSlots)
{
    CHECK(__Prepare() == OS_EOK);
    __PostReceive(0, receiveSlots);
    CHECK(__Start() == OS_EOK);
}

static bool
__CallsAre(
    _In_ int                  first,
    _In_ const enum HostCall* expected,
    _In_ int                  count)
{
    if (g_host.CallCount != first + count) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (g_host.Calls[first + i] != expected[i]) {
            return false;
        }
    }
    return true;
}

// Registers a device that must be turned down, and checks that nothing of
// it is left.
static void
__ExpectNoAdapter(
    _In_ enum USBSpeed speed)
{
    __RegisterDevice(speed, SYS_DEVICE_CONTENT_USB);
    CHECK(g_ethernet.Device == NULL && g_host.Buffer == NULL);
    CHECK(!g_host.In.Open && !g_host.Out.Open);
}

static void
__TestCreate(void)
{
    static const uint8_t      expectedMac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    static const enum HostCall createCalls[] = { HOST_SET_INTERFACE, HOST_QUEUE_PERIODIC };
    UsbCdcAdapter_t*          adapter;

    // QEMU's adapter at full speed. Its first report arrives before the
    // driver knows the ID of the transfer.
    __Reset();
    g_host.EarlyReport = g_reportConnected;
    g_host.EarlyReportLength = sizeof(g_reportConnected);
    CHECK(OnLoad() == OS_EOK && g_usbhostEvents != NULL && g_worker != NULL);
    __RegisterDevice(USBSPEED_FULL, SYS_DEVICE_CONTENT_USB);
    adapter = __Adapter();

    // The configuration usbd selected is read by its position, and the MAC
    // address from the string the Ethernet descriptor names.
    CHECK(g_host.ConfigurationIndex == 1 && g_host.MacIndex == 3);
    CHECK(memcmp(g_ethernet.Mac, expectedMac, 6) == 0 && g_ethernet.State.DeviceId == TEST_DEVICE_ID);
    CHECK(g_ethernet.Config.MinRxSlots == 4 && g_ethernet.Config.Headroom == 0);
    CHECK(g_ethernet.Config.Tailroom == 22 && g_ethernet.Config.BufferAlignment == 64);
    CHECK(g_ethernet.Config.Features == 0);

    // The data interface is put in its idle setting, and the reports of the
    // interrupt endpoint are asked for.
    CHECK(__CallsAre(0, createCalls, 2));
    CHECK(g_host.SetInterfaces == 1 && g_host.Interface == 1 && g_host.Setting == 0);
    CHECK(g_subscriptions == 1 && g_host.PeriodicQueues == 1);
    CHECK(g_host.Periodic.Type == USBTRANSFER_TYPE_INTERRUPT && g_host.Periodic.Direction == USBTRANSFER_DIRECTION_IN);
    CHECK(g_host.Periodic.Address.EndpointAddress == 1 && g_host.Periodic.MaxPacketSize == 16);
    CHECK(g_host.Periodic.Address.DeviceAddress == 1 && g_host.Periodic.Address.PortAddress == 4);
    CHECK(g_host.Periodic.Length == 64 && g_host.BufferLength == 64 && g_host.Periodic.PeriodicInterval == 32);
    CHECK(g_host.Periodic.BufferHandle == 55 && g_host.Periodic.BufferOffset == 256);
    CHECK(g_host.Periodic.Speed == USBSPEED_FULL);
    // The buffer was zero before the transfer started, so a packet in it
    // can be told from what the allocation held.
    CHECK(g_host.Buffer[16] == 0 && g_host.Buffer[63] == 0);
    CHECK(adapter->State == USBCDC_CREATED && adapter->Receive.State == USBCDC_PIPE_CLOSED);
    CHECK(__Logged("USB CDC 18: usb 0525:a4a2 ECM adapter 52:54:00:12:34:56, bulk IN 82 and OUT 02 with 64-byte packets"));

    // The early report was read from the buffer: the link is up with the
    // first pass of the worker, which the registration asked for.
    CHECK(g_workerWakes >= 1 && g_ethernet.LinkReports == 0);
    __RunWorker();
    CHECK(g_ethernet.LinkReports == 1 && g_ethernet.Link.Carrier == 1 && g_ethernet.Link.Speed == 0);
    CHECK(g_ethernet.Link.FullDuplex == 1 && __Logged("USB CDC 18: link up"));
    __RunWorker();
    CHECK(g_ethernet.LinkReports == 1 && g_warnings == 0 && g_errors == 0);
    __Teardown();
    CHECK(g_host.PeriodicDequeues == 1 && g_host.BufferFrees == 1);

    // The RTL8153 at SuperSpeed: its endpoints, and the poll interval of
    // its interrupt endpoint.
    __Reset();
    g_host.Configuration = g_rtl8153Ecm;
    g_host.ConfigurationLength = sizeof(g_rtl8153Ecm);
    __Setup(USBSPEED_SUPER);
    adapter = __Adapter();
    CHECK(adapter->Receive.Endpoint.Address == 0x81 && adapter->Receive.Endpoint.MaxBurst == 3);
    CHECK(adapter->Transmit.Endpoint.Address == 0x02 && adapter->Transmit.Endpoint.MaxPacketSize == 1024);
    CHECK(g_host.Periodic.Address.EndpointAddress == 3 && g_host.Periodic.PeriodicInterval == 8);
    CHECK(g_ethernet.LinkReports == 1 && g_ethernet.Link.Carrier == 0 && __Logged("USB CDC 18: link down"));
    __Teardown();

    // An adapter without an interrupt endpoint counts as connected.
    __Reset();
    memcpy(g_bytes, g_qemuEcm, sizeof(g_qemuEcm));
    g_bytes[QEMU_INTERRUPT + 3] = 0x02;
    g_host.Configuration = g_bytes;
    __Setup(USBSPEED_FULL);
    CHECK(g_subscriptions == 0 && g_host.PeriodicQueues == 0 && g_host.Buffer == NULL);
    CHECK(g_ethernet.LinkReports == 1 && g_ethernet.Link.Carrier == 1);
    __Teardown();
    CHECK(g_host.PeriodicDequeues == 0);

    // An adapter whose only data setting has the endpoints is not asked to
    // select a setting, neither now nor before its first run.
    __Reset();
    memcpy(g_bytes, g_qemuEcm, QEMU_DATA_IDLE);
    memcpy(&g_bytes[QEMU_DATA_IDLE], &g_qemuEcm[QEMU_DATA], sizeof(g_qemuEcm) - QEMU_DATA);
    g_bytes[QEMU_DATA_IDLE + 3] = 0x00;
    g_host.Configuration = g_bytes;
    g_host.ConfigurationLength = sizeof(g_qemuEcm) - 9;
    __Setup(USBSPEED_FULL);
    CHECK(g_host.SetInterfaces == 0);
    CHECK(__Prepare() == OS_EOK && g_host.SetInterfaces == 0 && g_host.In.Open && g_host.Out.Open);
    CHECK(__Stop() == OS_EOK);
    __Teardown();

    // What is not an adapter is left alone. Nothing of it is kept.
    __Reset();
    CHECK(OnLoad() == OS_EOK);
    g_host.ConfigurationIndex = 0xEE;
    __RegisterDevice(USBSPEED_FULL, SYS_DEVICE_CONTENT_BASE);
    CHECK(g_ethernet.Device == NULL && g_host.ConfigurationIndex == 0xEE);

    // A serial adapter gets one line that is no warning: every CDC device is
    // offered to this driver.
    memcpy(g_bytes, g_qemuEcm, sizeof(g_qemuEcm));
    g_bytes[QEMU_CONTROL_SUBCLASS] = 0x02;
    g_host.Configuration = g_bytes;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(__Logged("USB CDC 18: usb 0525:a4a2 is not driven, it has no CDC Ethernet (ECM) control interface"));
    CHECK(g_warnings == 0 && g_errors == 0 && g_host.SetInterfaces == 0 && g_host.MacIndex == 0);
    g_host.Configuration = g_qemuEcm;

    // Each step of the setup that fails: one error line, and no adapter.
    g_host.ConfigurationCode = USBTRANSFERCODE_STALL;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_errors == 1 && g_host.MacIndex == 0);
    g_host.MacCode = USBTRANSFERCODE_NORESPONSE;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_errors == 2 && g_host.SetInterfaces == 0);
    g_host.MacText = "015400123456";
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_errors == 3 && g_host.SetInterfaces == 0 && __Logged("\"015400123456\" is not a usable address"));
    g_host.MacText = "525400123456";
    g_host.SetInterfaceCode = USBTRANSFERCODE_STALL;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_errors == 4 && g_host.SetInterfaces == 1 && g_host.PeriodicQueues == 0);
    g_ethernet.RegisterStatus = OS_EOOM;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_errors == 5 && g_host.PeriodicQueues == 0);
    g_ethernet.RegisterStatus = OS_EOK;

    // The link reports cannot be started: the adapter is taken out again.
    g_failSubscribe = true;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_host.PeriodicQueues == 0 && g_errors == 7);
    g_failSubscribe = false;
    g_host.FailBuffer = true;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_host.PeriodicQueues == 0 && g_errors == 9);
    g_host.FailBuffer = false;
    g_host.PeriodicStatus = OS_EDEVFAULT;
    __ExpectNoAdapter(USBSPEED_FULL);
    CHECK(g_host.PeriodicQueues == 0 && g_host.BufferFrees == 1 && g_errors == 11);

    // After all that a good device is still taken.
    __RegisterDevice(USBSPEED_FULL, SYS_DEVICE_CONTENT_USB);
    CHECK(g_ethernet.Device != NULL && g_host.PeriodicQueues == 1);
    __Teardown();
    puts("USB CDC create: descriptors, MAC, idle data setting, registration and link reports in order, "
         "a report before the transfer ID is known is read, every failing step leaves nothing behind passed");
}

static void
__TestRun(void)
{
    static const enum HostCall prepareCalls[] = { HOST_SET_INTERFACE, HOST_OPEN_IN, HOST_OPEN_OUT };
    static const uint32_t      lengths[4] = { 60, 64, 42, 1514 };
    UsbCdcAdapter_t*           adapter;
    int                        calls;
    uint32_t                   i;

    // Full speed, as QEMU's adapter.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    calls = g_host.CallCount;

    // Prepare selects the data setting with the endpoints and opens one
    // pipe per pool: the receive pool on bulk IN, the transmit pool on bulk
    // OUT. Nothing is copied: the controller driver gets the client's pools.
    CHECK(__Prepare() == OS_EOK && adapter->State == USBCDC_PREPARED);
    CHECK(__CallsAre(calls, prepareCalls, 3));
    CHECK(g_host.SetInterfaces == 2 && g_host.Interface == 1 && g_host.Setting == 1);
    CHECK(g_host.In.Description.EndpointAddress == 0x82 && g_host.In.Description.MaxPacketSize == 64);
    CHECK(g_host.In.Description.PoolHandle == TEST_RX_HANDLE && g_host.In.Description.PoolOffset == 0);
    CHECK(g_host.In.Description.SlotSize == TEST_SLOT_SIZE && g_host.In.Description.SlotCount == TEST_RX_SLOTS);
    CHECK(g_host.In.Description.MaxBurst == 0);
    CHECK(g_host.Out.Description.EndpointAddress == 0x02 && g_host.Out.Description.MaxPacketSize == 64);
    CHECK(g_host.Out.Description.PoolHandle == TEST_TX_HANDLE && g_host.Out.Description.SlotCount == TEST_TX_SLOTS);
    CHECK(g_host.In.Context.controller_driver_id == 13 && g_host.In.Context.controller_device_id == 12);
    CHECK(g_host.In.Context.device_address == 1 && g_host.In.Context.speed == USBSPEED_FULL);

    // Receive slots that are posted before the start wait in the driver.
    __PostReceive(0, 16);
    CHECK(g_host.In.Messages == 0 && adapter->Receive.WaitingCount == 16);
    // Frames are not taken before the start either.
    CHECK(__Send(0, 60) == OS_EBUSY);

    // The start asks for frames to the adapter itself and for broadcasts,
    // on the control interface, and gives the controller four receive
    // slots, which is the most at full speed, in one message.
    CHECK(__Start() == OS_EOK && adapter->State == USBCDC_RUNNING);
    CHECK(g_host.PacketFilters == 1 && g_host.FilterValue == 0x000c && g_host.FilterIndex == 0);
    CHECK(g_host.In.Messages == 1 && g_host.In.LastMessage == 4 && g_host.In.FifoCount == 4);
    for (i = 0; i < 4; i++) {
        CHECK(g_host.In.Fifo[i] == i && g_host.In.Requests[i].offset == 0 && g_host.In.Requests[i].length == 1536);
    }

    // Four frames of one client batch leave in one message, when the batch
    // ends. Short frames are filled up with zeros, and a frame of 64 bytes
    // gets one more byte, as 64 is the packet size.
    memset(g_txMemory, 0xff, sizeof(g_txMemory));
    for (i = 0; i < 4; i++) {
        CHECK(__Send(i, lengths[i]) == OS_EOK);
    }
    CHECK(g_host.Out.Messages == 0);
    __BatchEnd();
    CHECK(g_host.Out.Messages == 1 && g_host.Out.LastMessage == 4);
    CHECK(g_host.Out.Requests[0].length == 60 && g_host.Out.Requests[1].length == 65);
    CHECK(g_host.Out.Requests[2].length == 60 && g_host.Out.Requests[3].length == 1514);
    CHECK(g_host.Out.Requests[2].slot == 2 && g_host.Out.Requests[2].offset == 0);
    CHECK(g_txMemory[1 * TEST_SLOT_SIZE + 63] == 0xff && g_txMemory[1 * TEST_SLOT_SIZE + 64] == 0x00);
    CHECK(g_txMemory[1 * TEST_SLOT_SIZE + 65] == 0xff);
    CHECK(g_txMemory[2 * TEST_SLOT_SIZE + 41] == 0xff && g_txMemory[2 * TEST_SLOT_SIZE + 42] == 0x00);
    CHECK(g_txMemory[2 * TEST_SLOT_SIZE + 59] == 0x00 && g_txMemory[2 * TEST_SLOT_SIZE + 60] == 0xff);
    CHECK(g_txMemory[3 * TEST_SLOT_SIZE + 1514] == 0xff && g_txMemory[0 * TEST_SLOT_SIZE + 60] == 0xff);
    // A batch end with nothing new sends nothing.
    __BatchEnd();
    CHECK(g_host.Out.Messages == 1 && g_host.In.Messages == 1);
    // A frame that starts so late in its slot that the padding would pass
    // the end of the slot is refused, and nothing is written.
    g_txSlots[5].Offset = TEST_SLOT_SIZE - 58;
    CHECK(__Send(5, 42) == OS_EINVALPARAMS && g_txMemory[5 * TEST_SLOT_SIZE + TEST_SLOT_SIZE - 16] == 0xff);
    CHECK(g_txMemory[6 * TEST_SLOT_SIZE] == 0xff);
    g_txSlots[5].Offset = 0;
    __BatchEnd();
    CHECK(g_host.Out.Messages == 1);

    // The results come in one event. The worker gives the four frames back
    // to the client with their own lengths, without the padding.
    g_workerWakes = 0;
    __FinishOldest(&g_host.Out, 4, 0);
    CHECK(g_workerWakes == 1 && g_ethernet.Completions == 0);
    __RunWorker();
    CHECK(g_ethernet.Completions == 4);
    for (i = 0; i < 4; i++) {
        CHECK(g_ethernet.Order[i] == i && g_txSlots[i].Completions == 1 && g_txSlots[i].Status == OS_EOK);
        CHECK(g_txSlots[i].CompletedLength == lengths[i]);
    }
    CHECK(adapter->Transmit.InFlight == 0);

    // Two frames arrive. Their slots go to the client, and two slots that
    // waited take their place with the controller, in one message.
    __FinishOldest(&g_host.In, 1, 60);
    __FinishOldest(&g_host.In, 1, 1514);
    __RunWorker();
    CHECK(g_ethernet.Completions == 6 && g_ethernet.Order[4] == 1000 && g_ethernet.Order[5] == 1001);
    CHECK(g_rxSlots[0].Status == OS_EOK && g_rxSlots[0].CompletedLength == 60);
    CHECK(g_rxSlots[1].CompletedLength == 1514);
    CHECK(g_host.In.Messages == 2 && g_host.In.LastMessage == 2 && g_host.In.FifoCount == 4);
    CHECK(g_host.In.Fifo[2] == 4 && g_host.In.Fifo[3] == 5 && adapter->Receive.WaitingCount == 10);

    // A transfer of no bytes is the empty packet behind a frame of 64
    // bytes. It is no frame and no error: its slot waits for its next turn.
    __FinishOldest(&g_host.In, 1, 64);
    __RunWorker();
    CHECK(g_ethernet.Completions == 7 && g_rxSlots[2].CompletedLength == 64);
    {
        const uint32_t                   slot = 3;
        const struct ctt_usb_pipe_result empty = { .slot = slot, .status = OS_EOK };

        __HostTake(&g_host.In, slot);
        __DeliverEvent(g_host.In.Id, g_host.In.Round, &empty, 1);
        __RunWorker();
        CHECK(g_ethernet.Completions == 7 && g_rxSlots[slot].Completions == 0 && g_ethernet.ReceiveDrops == 0);
        CHECK(g_host.In.FifoCount == 4 && adapter->Receive.WaitingCount == 9);
    }

    // 13 bytes are no frame, and neither are 1515: counted as errors, and
    // the slots are used again. 14 bytes are a frame.
    __FinishOldest(&g_host.In, 1, 13);
    __FinishOldest(&g_host.In, 1, 1515);
    __FinishOldest(&g_host.In, 1, 14);
    __RunWorker();
    CHECK(g_ethernet.ReceiveDrops == 2 && g_ethernet.Completions == 8);
    CHECK(g_rxSlots[4].Completions == 0 && g_rxSlots[5].Completions == 0);
    CHECK(g_rxSlots[6].Completions == 1 && g_rxSlots[6].CompletedLength == 14);
    CHECK(g_host.In.FifoCount == 4);

    // Receive slots posted during the run go out at the end of their batch
    // when the controller has room, and wait when it has not.
    __PostReceive(16, 4);
    CHECK(g_host.In.FifoCount == 4 && adapter->Receive.WaitingCount == 12);
    CHECK(g_warnings == 0 && g_errors == 0 && g_ethernet.Faults == 0);
    CHECK(__Stop() == OS_EOK && adapter->State == USBCDC_CREATED);
    __Teardown();

    // High speed: 32 receive slots are with the controller at a time, which
    // is also the most one message carries.
    __Reset();
    g_host.Out.SlotLimit = 8;
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    __StartRun(40);
    CHECK(g_host.In.Messages == 1 && g_host.In.LastMessage == 32 && adapter->Receive.WaitingCount == 8);
    __FinishOldest(&g_host.In, 3, 100);
    __RunWorker();
    CHECK(g_host.In.Messages == 2 && g_host.In.LastMessage == 3 && g_host.In.FifoCount == 32);

    // The controller driver takes eight transmit slots at once here. The
    // ninth frame is refused as a full queue, and taken when one has left.
    for (i = 0; i < 8; i++) {
        CHECK(__Send(i, 100) == OS_EOK);
    }
    CHECK(__Send(8, 100) == OS_EBUSY);
    __BatchEnd();
    CHECK(g_host.Out.Messages == 1 && g_host.Out.LastMessage == 8);
    CHECK(__Send(8, 100) == OS_EBUSY);
    __FinishOldest(&g_host.Out, 1, 0);
    CHECK(__Send(8, 100) == OS_EBUSY);
    __RunWorker();
    CHECK(__Send(8, 100) == OS_EOK);
    __BatchEnd();
    CHECK(g_host.Out.Messages == 2 && g_host.Out.LastMessage == 1);
    CHECK(__Stop() == OS_EOK);
    __Teardown();

    // The RTL8153 at SuperSpeed: the burst size of each endpoint goes to its
    // pipe, and the packet size of 1024 decides which frames get the extra
    // byte.
    __Reset();
    g_host.Configuration = g_rtl8153Ecm;
    g_host.ConfigurationLength = sizeof(g_rtl8153Ecm);
    __Setup(USBSPEED_SUPER);
    __StartRun(40);
    CHECK(g_host.In.Description.EndpointAddress == 0x81 && g_host.In.Description.MaxPacketSize == 1024);
    CHECK(g_host.In.Description.MaxBurst == 3 && g_host.Out.Description.MaxBurst == 3);
    CHECK(g_host.Out.Description.EndpointAddress == 0x02 && g_host.In.LastMessage == 32);
    CHECK(__Send(0, 1024) == OS_EOK && __Send(1, 512) == OS_EOK && __Send(2, 64) == OS_EOK);
    __BatchEnd();
    CHECK(g_host.Out.Requests[0].length == 1025 && g_host.Out.Requests[1].length == 512);
    CHECK(g_host.Out.Requests[2].length == 64);
    CHECK(__Stop() == OS_EOK);
    __Teardown();

    // A packet filter the adapter does not take is no reason not to start.
    __Reset();
    __Setup(USBSPEED_FULL);
    CHECK(__Prepare() == OS_EOK);
    g_host.FilterCode = USBTRANSFERCODE_STALL;
    CHECK(__Start() == OS_EOK && g_host.PacketFilters == 1 && g_errors == 0 && g_warnings == 0);
    CHECK(__Stop() == OS_EOK);
    __Teardown();
    puts("USB CDC run: one pipe per pool, one message per client batch, 4 receive slots in flight at full speed "
         "and 32 above, padding, frame lengths and a full queue passed");
}

static void
__TestResults(void)
{
    static const uint32_t      firstPair[2] = { 2, 0 };
    static const uint32_t      secondPair[2] = { 3, 1 };
    struct ctt_usb_pipe_result results[4];
    UsbCdcAdapter_t*           adapter;
    uint32_t                   slots[USB_PIPE_REQUESTS_MAX];
    uint32_t                   i;

    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    __StartRun(8);
    for (i = 0; i < 4; i++) {
        CHECK(__Send(i, 100 + i) == OS_EOK);
    }
    __BatchEnd();

    // Results in another order than the requests, in two events before the
    // worker runs: the client gets them in the order they arrived.
    __Finish(&g_host.Out, firstPair, 2, OS_EOK, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __Finish(&g_host.Out, secondPair, 2, OS_EOK, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __RunWorker();
    CHECK(g_ethernet.Completions == 4 && g_ethernet.Order[0] == 2 && g_ethernet.Order[1] == 0);
    CHECK(g_ethernet.Order[2] == 3 && g_ethernet.Order[3] == 1 && g_txSlots[3].CompletedLength == 103);

    // Results that must not be taken: another round, a pipe nobody has, a
    // slot outside the pool, a slot that was not sent, and a second result
    // for a slot. None of them reaches the client or wakes the worker.
    CHECK(__Send(4, 100) == OS_EOK);
    __BatchEnd();
    g_workerWakes = 0;
    results[0] = (struct ctt_usb_pipe_result) { .slot = 4, .status = OS_EOK, .length = 100 };
    __DeliverEvent(g_host.Out.Id, g_host.Out.Round + 1, results, 1);
    __DeliverEvent(999, g_host.Out.Round, results, 1);
    results[0].slot = TEST_TX_SLOTS;
    __DeliverEvent(g_host.Out.Id, g_host.Out.Round, results, 1);
    results[0].slot = 200;
    __DeliverEvent(g_host.Out.Id, g_host.Out.Round, results, 1);
    results[0].slot = 5;
    __DeliverEvent(g_host.Out.Id, g_host.Out.Round, results, 1);
    CHECK(g_workerWakes == 0);
    __RunWorker();
    CHECK(g_ethernet.Completions == 4 && adapter->Transmit.InFlight == 1);
    // The real result is taken once. Its copy in the same event is not.
    results[0] = (struct ctt_usb_pipe_result) { .slot = 4, .status = OS_EOK, .length = 100 };
    results[1] = results[0];
    __HostTake(&g_host.Out, 4);
    __DeliverEvent(g_host.Out.Id, g_host.Out.Round, results, 2);
    CHECK(g_workerWakes == 1);
    __RunWorker();
    CHECK(g_ethernet.Completions == 5 && g_txSlots[4].Completions == 1 && adapter->Transmit.InFlight == 0);
    // What was dropped is logged once, as a warning.
    CHECK(g_warnings == 1 && __Logged("results of the bulk OUT pipe named an old round or a slot that was not sent"));

    // A message that cannot be sent: its frames go back to the client with
    // the error, through the worker like every result.
    g_host.Out.SubmitStatus = OS_EUNKNOWN;
    CHECK(__Send(6, 100) == OS_EOK && __Send(7, 100) == OS_EOK);
    g_workerWakes = 0;
    __BatchEnd();
    CHECK(g_host.Out.Messages == 2 && g_workerWakes == 1 && g_ethernet.Completions == 5);
    __RunWorker();
    CHECK(g_ethernet.Completions == 7 && g_txSlots[6].Status == OS_EUNKNOWN && g_txSlots[7].Status == OS_EUNKNOWN);
    CHECK(g_txSlots[6].CompletedLength == 0 && adapter->Transmit.InFlight == 0 && g_warnings == 2);
    // The second message that cannot be sent is handled the same way, but
    // not logged again.
    g_host.Out.SubmitStatus = OS_EUNKNOWN;
    CHECK(__Send(7, 100) == OS_EOK);
    __BatchEnd();
    __RunWorker();
    CHECK(g_ethernet.Completions == 8 && g_txSlots[7].Completions == 2 && g_warnings == 2);
    CHECK(__Send(6, 100) == OS_EOK);
    __BatchEnd();
    CHECK(g_host.Out.Messages == 3 && g_host.Out.Queued[6]);

    // Receive slots of a message that cannot be sent wait and go out with
    // the next pass. The client does not see them.
    __PostReceive(8, 2);
    CHECK(g_host.In.FifoCount == 10);
    __FinishOldest(&g_host.In, 2, 200);
    g_host.In.SubmitStatus = OS_EUNKNOWN;
    __PostReceive(10, 2);
    CHECK(g_host.In.FifoCount == 8 && g_host.In.Messages == 2);
    __RunWorker();
    CHECK(g_host.In.FifoCount == 10 && g_host.In.Messages == 3 && g_host.In.LastMessage == 2);
    CHECK(g_rxSlots[10].Completions == 0 && g_rxSlots[11].Completions == 0);
    CHECK(g_rxSlots[0].CompletedLength == 200 && g_rxSlots[1].CompletedLength == 200);

    // The controller driver refuses requests, here with OS_EBUSY as for a
    // full ring. A receive slot is tried again. A frame goes back to the
    // client with the error. A good transfer in between starts the count
    // again, and eight refusals in a row stop the session with one line.
    // The two receive slots of the message that was not sent count as
    // refused as well.
    CHECK(adapter->Receive.FailureStreak == 2);
    for (i = 0; i < 5; i++) {
        slots[0] = g_host.In.Fifo[0];
        __Finish(&g_host.In, slots, 1, OS_EBUSY, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
        __RunWorker();
        CHECK(g_ethernet.Faults == 0 && g_host.In.FifoCount == 10 && adapter->Receive.FailureStreak == 3 + i);
    }
    __FinishOldest(&g_host.In, 1, 300);
    __RunWorker();
    CHECK(adapter->Receive.FailureStreak == 0 && g_errors == 0 && g_host.In.FifoCount == 9);
    slots[0] = 6;
    __Finish(&g_host.Out, slots, 1, OS_EBUSY, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __RunWorker();
    CHECK(g_txSlots[6].Completions == 2 && g_txSlots[6].Status == OS_EBUSY && g_ethernet.Faults == 0);
    for (i = 0; i < 8; i++) {
        CHECK(g_ethernet.Faults == 0);
        slots[0] = g_host.In.Fifo[0];
        __Finish(&g_host.In, slots, 1, OS_EBUSY, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
        __RunWorker();
    }
    CHECK(g_ethernet.Faults == 1 && g_ethernet.FaultStatus == OS_EDEVFAULT && g_errors == 1);
    CHECK(__Logged("8 transfers in a row failed on the bulk IN endpoint"));
    CHECK(__Stop() == OS_EOK);
    __Teardown();
    puts("USB CDC results: order kept, old rounds, foreign pipes, unknown and repeated slots dropped, a message "
         "that cannot be sent, refused requests and their limit passed");
}

static void
__TestEndpointErrors(void)
{
    static const enum HostCall inRecovery[] = { HOST_FLUSH_IN, HOST_CLEAR_HALT, HOST_ENDPOINT_RESET };
    static const enum HostCall outRecovery[] = { HOST_FLUSH_OUT, HOST_CLEAR_HALT, HOST_ENDPOINT_RESET };
    struct ctt_usb_pipe_result results[2];
    UsbCdcAdapter_t*           adapter;
    uint32_t                   slots[USB_PIPE_REQUESTS_MAX];
    uint32_t                   oldRound;
    int                        calls;
    uint32_t                   i;

    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    __StartRun(8);

    // The bulk IN endpoint stalls on the first of eight transfers. The
    // controller halts the endpoint, and the seven behind it wait. The
    // driver takes all of them back, clears the halt on the device, resets
    // the endpoint at the controller, both with the full endpoint address,
    // and submits the eight slots again in one message.
    // The result of slot 5 arrives while the flush is under way. A flush
    // takes every slot back without a result, so that one is forgotten and
    // slot 5 is submitted again like the others.
    calls = g_host.CallCount;
    oldRound = g_host.In.Round;
    g_host.In.ResultDuringFlush = 5 + 1;
    slots[0] = 0;
    __Finish(&g_host.In, slots, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_STALL, 0);
    __RunWorker();
    CHECK(__CallsAre(calls, inRecovery, 3));
    CHECK(g_host.HaltEndpoint == 0x82 && g_host.ResetEndpoint == 0x82);
    CHECK(g_host.In.Round == oldRound + 1 && adapter->Receive.Round == oldRound + 1);
    CHECK(g_host.In.Messages == 2 && g_host.In.LastMessage == 8 && g_host.In.FifoCount == 8);
    CHECK(adapter->Receive.InFlight == 8 && adapter->Receive.WaitingCount == 0 && g_host.In.Queued[5]);
    __RunWorker();
    CHECK(g_rxSlots[5].Completions == 0);
    CHECK(g_ethernet.Completions == 0 && g_ethernet.Faults == 0 && adapter->Receive.Health == USBCDC_PIPE_HEALTHY);
    CHECK(g_warnings == 1 && __Logged("a transfer on the bulk IN endpoint failed, the endpoint was reset"));

    // A result of the old round arrives late. The slot it names is with the
    // controller again, and the result is not taken for its new transfer.
    results[0] = (struct ctt_usb_pipe_result) { .slot = 1, .status = OS_EOK, .length = 100 };
    __DeliverEvent(g_host.In.Id, oldRound, results, 1);
    __RunWorker();
    CHECK(g_ethernet.Completions == 0 && g_host.In.FifoCount == 8);
    // The dropped result is worth one warning of its own.
    CHECK(g_warnings == 2 && __Logged("results of the bulk IN pipe named an old round"));
    __FinishOldest(&g_host.In, 8, 100);
    __RunWorker();
    CHECK(g_ethernet.Completions == 8 && adapter->Receive.FailureStreak == 0);

    // The bulk OUT endpoint fails with another bus error behind a good
    // frame. The frames that were with the controller may or may not have
    // left, so they all go back to the client with an error.
    for (i = 0; i < 4; i++) {
        CHECK(__Send(i, 100) == OS_EOK);
    }
    __BatchEnd();
    calls = g_host.CallCount;
    results[0] = (struct ctt_usb_pipe_result) { .slot = 0, .status = OS_EOK, .length = 100 };
    results[1] = (struct ctt_usb_pipe_result) {
        .slot = 1, .status = OS_EOK, .result = CTT_USB_TRANSFER_STATUS_NORESPONSE
    };
    __HostTake(&g_host.Out, 0);
    __HostTake(&g_host.Out, 1);
    __DeliverEvent(g_host.Out.Id, g_host.Out.Round, results, 2);
    __RunWorker();
    CHECK(__CallsAre(calls, outRecovery, 3));
    CHECK(g_host.HaltEndpoint == 0x02 && g_host.ResetEndpoint == 0x02);
    CHECK(g_ethernet.Completions == 12 && g_txSlots[0].Status == OS_EOK && g_txSlots[1].Status == OS_EDEVFAULT);
    CHECK(g_txSlots[2].Status == OS_EDEVFAULT && g_txSlots[3].Status == OS_EDEVFAULT);
    CHECK(g_txSlots[2].Completions == 1 && adapter->Transmit.InFlight == 0 && g_host.Out.FifoCount == 0);
    // The first reset of each pipe is logged, and no later one.
    CHECK(g_warnings == 3 && g_ethernet.Faults == 0);
    CHECK(__Send(0, 100) == OS_EOK);
    __BatchEnd();
    slots[0] = 0;
    __Finish(&g_host.Out, slots, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_BABBLE, 0);
    __RunWorker();
    CHECK(g_warnings == 3 && g_txSlots[0].Completions == 2 && g_txSlots[0].Status == OS_EDEVFAULT);
    CHECK(__Stop() == OS_EOK);
    __Teardown();

    // A step of the recovery fails: the session is stopped with a fault,
    // and nothing is submitted on that pipe.
    for (i = 0; i < 3; i++) {
        __Reset();
        __Setup(USBSPEED_HIGH);
        adapter = __Adapter();
        __StartRun(4);
        if (i == 0) {
            g_host.In.FlushStatus = OS_ETIMEOUT;
        } else if (i == 1) {
            g_host.ClearHaltCode = USBTRANSFERCODE_NORESPONSE;
        } else {
            g_host.EndpointResetStatus = OS_EBUSY;
        }
        slots[0] = 0;
        __Finish(&g_host.In, slots, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_STALL, 0);
        __RunWorker();
        CHECK(g_ethernet.Faults == 1 && g_errors == 1 && g_host.In.Messages == 1);
        CHECK(g_ethernet.FaultStatus == (i == 0 ? OS_ETIMEOUT : (i == 1 ? OS_EDEVFAULT : OS_EBUSY)));
        CHECK(adapter->Receive.Health == USBCDC_PIPE_FAILED);
        // The client stops the session, which closes the pipes.
        CHECK(__Stop() == OS_EOK && !g_host.In.Open && adapter->Receive.Health == USBCDC_PIPE_HEALTHY);
        __Teardown();
    }
    puts("USB CDC endpoint errors: flush, clear halt, endpoint reset and resubmission for bulk IN, frames "
         "returned with an error for bulk OUT, a failing step faults the session passed");
}

static void
__TestStop(void)
{
    static const enum HostCall stopCalls[] = { HOST_FLUSH_IN, HOST_CLOSE_IN, HOST_FLUSH_OUT, HOST_CLOSE_OUT };
    static const enum HostCall reopenCalls[] = { HOST_OPEN_IN, HOST_OPEN_OUT };
    static const enum HostCall halfCalls[] = { HOST_OPEN_IN, HOST_OPEN_OUT, HOST_FLUSH_IN, HOST_CLOSE_IN };
    UsbCdcAdapter_t*           adapter;
    uint32_t                   inId;
    int                        calls;
    int                        i;

    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    __StartRun(8);
    CHECK(__Send(0, 100) == OS_EOK && __Send(1, 100) == OS_EOK);
    __BatchEnd();
    inId = g_host.In.Id;

    // A stop with slots in flight in both directions: each pipe is flushed
    // and closed. After that the controller driver has nothing of the pools.
    calls = g_host.CallCount;
    CHECK(__Stop() == OS_EOK && adapter->State == USBCDC_CREATED);
    CHECK(__CallsAre(calls, stopCalls, 4) && !g_host.In.Open && !g_host.Out.Open);
    CHECK(adapter->Receive.State == USBCDC_PIPE_CLOSED && adapter->Receive.InFlight == 0);
    CHECK(adapter->Receive.WaitingCount == 0 && adapter->Transmit.InFlight == 0);
    // The driver itself gives no slot back: the shared code cancels them.
    CHECK(g_ethernet.Completions == 0);

    // The next run opens new pipes. The data setting is kept as it is.
    calls = g_host.CallCount;
    CHECK(__Prepare() == OS_EOK && __CallsAre(calls, reopenCalls, 2));
    CHECK(g_host.SetInterfaces == 2 && g_host.In.Id != inId);
    __PostReceive(0, 8);
    CHECK(__Start() == OS_EOK && g_host.In.FifoCount == 8);

    // A flush that fails, one that gets no answer and a close that fails:
    // the stop reports each, gives nothing up, and the next call goes on.
    g_host.In.FlushStatus = OS_EBUSY;
    CHECK(__Stop() == OS_EBUSY && adapter->State == USBCDC_STOPPING && g_host.In.Open);
    CHECK(adapter->Receive.State == USBCDC_PIPE_OPEN && adapter->Receive.InFlight == 8);
    g_host.In.FlushStatus = OS_ETIMEOUT;
    CHECK(__Stop() == OS_ETIMEOUT && g_host.In.Open && g_host.Out.Open);
    g_host.In.CloseStatus = OS_EBUSY;
    CHECK(__Stop() == OS_EBUSY && g_host.In.Open && g_host.Out.Open && adapter->State == USBCDC_STOPPING);
    g_host.Out.CloseStatus = OS_ETIMEOUT;
    CHECK(__Stop() == OS_ETIMEOUT && !g_host.In.Open && g_host.Out.Open);
    CHECK(adapter->Receive.State == USBCDC_PIPE_CLOSED && adapter->Transmit.State == USBCDC_PIPE_OPEN);
    // While the stop has not worked, no frame is taken.
    CHECK(__Send(0, 100) == OS_EBUSY);
    CHECK(__Stop() == OS_EOK && !g_host.Out.Open && adapter->State == USBCDC_CREATED);
    CHECK(__Stop() == OS_EOK && g_ethernet.Completions == 0);

    // The controller driver no longer has the pipes, as after its
    // controller was taken down. It says so, and that is as good as a close.
    __StartRun(4);
    g_host.In.Open = false;
    g_host.Out.Open = false;
    calls = g_host.CallCount;
    CHECK(__Stop() == OS_EOK && g_host.CallCount == calls + 2);
    CHECK(adapter->Receive.State == USBCDC_PIPE_CLOSED && adapter->Transmit.State == USBCDC_PIPE_CLOSED);
    // The same answer to the close, after a flush that still worked.
    __StartRun(4);
    g_host.In.CloseStatus = OS_ENOENT;
    CHECK(__Stop() == OS_EOK && adapter->Receive.State == USBCDC_PIPE_CLOSED);
    g_host.In.Open = false;

    // The second pipe cannot be opened, here on a controller without pipes.
    // The stop that follows a failed prepare closes the first.
    g_host.Out.OpenStatus = OS_ENOTSUPPORTED;
    calls = g_host.CallCount;
    CHECK(__Prepare() == OS_ENOTSUPPORTED && adapter->State == USBCDC_CREATED && g_host.In.Open);
    CHECK(__Logged("has no pipes, which only xHCI controllers have"));
    CHECK(__Stop() == OS_EOK && __CallsAre(calls, halfCalls, 4) && !g_host.In.Open);

    // A session without a receive pool, and a data setting that cannot be
    // selected on an adapter that came up with it idle.
    g_ethernet.NoReceivePool = true;
    CHECK(__Prepare() == OS_ENOENT && !g_host.In.Open && !g_host.Out.Open);
    g_ethernet.NoReceivePool = false;
    CHECK(__Stop() == OS_EOK);
    __Teardown();

    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    g_host.SetInterfaceCode = USBTRANSFERCODE_STALL;
    CHECK(__Prepare() == OS_EDEVFAULT && g_host.In.Opens == 0 && adapter->DataInterface == USBCDC_DATA_IDLE);
    CHECK(__Stop() == OS_EOK);
    CHECK(__Prepare() == OS_EOK && g_host.SetInterfaces == 3 && adapter->DataInterface == USBCDC_DATA_SELECTED);
    CHECK(__Stop() == OS_EOK);

    // A pipe whose slots the controller driver limits to none cannot run.
    g_host.In.SlotLimit = 0;
    CHECK(__Prepare() == OS_EOK && adapter->Receive.InFlightLimit == 0);
    __PostReceive(0, 4);
    CHECK(__Start() == OS_EOK && g_host.In.Messages == 0);
    CHECK(__Stop() == OS_EOK);
    g_host.In.SlotLimit = 63;

    // The warning about a pipe that cannot be closed comes once, however
    // often the stop is tried.
    __StartRun(4);
    for (i = 0; i < 3; i++) {
        g_host.In.CloseStatus = OS_EBUSY;
        CHECK(__Stop() == OS_EBUSY);
    }
    CHECK(__Stop() == OS_EOK);
    __Teardown();
    puts("USB CDC stop: flush and close per pipe, a failing or unanswered flush or close keeps the pools and the "
         "next call goes on, a failed prepare is cleaned up by the stop passed");
}

// The controller driver ends the pipes of a pulled adapter itself. It has no
// mapping of the pools from here on, and answers a flush and a close with
// OS_ENOENT.
static void
__HostEndPipes(void)
{
    g_host.In.Open = false;
    g_host.Out.Open = false;
}

// The adapter was pulled and nobody removes it. The session is told 5 seconds
// after the pull, once and with one warning.
static void
__WaitForGoneFault(void)
{
    int warnings = g_warnings;

    CHECK(g_ethernet.Faults == 0);
    g_nowUs += 4999999;
    __RunWorker();
    CHECK(g_ethernet.Faults == 0 && g_warnings == warnings);
    g_nowUs += 1;
    __RunWorker();
    CHECK(g_ethernet.Faults == 1 && g_ethernet.FaultStatus == OS_ENOENT && g_warnings == warnings + 1);
    CHECK(__Logged("the adapter was pulled or its controller stopped, it is out of use"));
    g_nowUs += 60000000;
    __RunWorker();
    CHECK(g_ethernet.Faults == 1 && g_warnings == warnings + 1);
}

static void
__TestPulled(void)
{
    static const uint32_t      receive[4] = { 0, 1, 2, 3 };
    static const uint32_t      transmit[2] = { 0, 1 };
    static const enum HostCall flushes[] = { HOST_FLUSH_IN, HOST_FLUSH_OUT };
    UsbCdcAdapter_t*      adapter;
    int                   calls;
    int                   requests;
    int                   reports;

    __Reset();
    g_host.EarlyReport = g_reportConnected;
    g_host.EarlyReportLength = sizeof(g_reportConnected);
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    CHECK(g_ethernet.Link.Carrier == 1);
    __StartRun(8);
    CHECK(__Send(0, 100) == OS_EOK && __Send(1, 100) == OS_EOK);
    __BatchEnd();
    requests = g_host.In.RequestCount + g_host.Out.RequestCount;
    reports = g_ethernet.LinkReports;

    // The adapter is pulled. The controller driver gives every slot back
    // with OS_ENOENT. The frames go back with the error, the link goes down,
    // and nothing is submitted again: not the receive slots that came back, and
    // not the four that waited. No fault and no warning comes yet.
    __Finish(&g_host.In, receive, 4, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __Finish(&g_host.Out, transmit, 2, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __HostEndPipes();
    __RunWorker();
    CHECK(adapter->State == USBCDC_GONE && g_ethernet.Faults == 0);
    CHECK(g_ethernet.Completions == 2 && g_txSlots[0].Status == OS_ENOENT && g_txSlots[1].Status == OS_ENOENT);
    CHECK(g_rxSlots[0].Completions == 0 && g_host.In.RequestCount + g_host.Out.RequestCount == requests);
    CHECK(g_warnings == 0 && g_errors == 0);
    __RunWorker();
    CHECK(g_ethernet.LinkReports == reports + 1 && g_ethernet.Link.Carrier == 0 && g_ethernet.Link.Speed == 0);
    CHECK(__Logged("USB CDC 18: link down"));
    __WaitForGoneFault();
    CHECK(g_ethernet.LinkReports == reports + 1);

    // Every call of the client is refused, but for the stop. One flush per
    // pipe tells it that the controller driver has let go of the pools, and
    // no close is sent. The adapter stays registered
    // so the client can still close its session.
    CHECK(__Send(2, 100) == OS_ENOENT);
    g_ethernet.LockDepth = 1;
    CHECK(__Operations()->Submit(g_ethernet.Device, &g_rxSlots[9]) == OS_ENOENT);
    g_ethernet.LockDepth = 0;
    calls = g_host.CallCount;
    CHECK(__Stop() == OS_EOK && adapter->State == USBCDC_GONE);
    CHECK(g_host.CallCount == calls + 2 && __CallsAre(calls, flushes, 2));
    CHECK(adapter->Receive.State == USBCDC_PIPE_CLOSED && adapter->Transmit.State == USBCDC_PIPE_CLOSED);
    CHECK(__Prepare() == OS_ENOENT && g_host.In.Opens == 1);
    CHECK(__Start() == OS_ENOENT && g_ethernet.Device != NULL);
    CHECK(__Stop() == OS_EOK);
    // A link report of a pulled adapter changes nothing for the client.
    __DeliverReport(g_reportDisconnected, 16, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __DeliverReport(g_reportConnected, 32, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __RunWorker();
    CHECK(g_ethernet.Link.Carrier == 0);
    __Teardown();

    // Pulled while a stop is under way: the flush got no answer, then the
    // controller driver dropped the pipes. The next stop hears that they
    // are gone and succeeds.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    __StartRun(8);
    g_host.In.FlushStatus = OS_ETIMEOUT;
    CHECK(__Stop() == OS_ETIMEOUT && adapter->State == USBCDC_STOPPING);
    __Finish(&g_host.In, receive, 4, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __HostEndPipes();
    __RunWorker();
    CHECK(adapter->State == USBCDC_GONE && g_ethernet.Faults == 0 && g_host.In.Messages == 1);
    CHECK(__Stop() == OS_EOK && adapter->Receive.State == USBCDC_PIPE_CLOSED);
    __Teardown();

    // Pulled between the prepare and the start: no slot was queued, so no
    // result came with the pull. The first slots that are submitted come back
    // with OS_ENOENT, and the driver learns of the pull from those.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    CHECK(__Prepare() == OS_EOK);
    __PostReceive(0, 4);
    CHECK(__Start() == OS_EOK && g_host.In.Messages == 1);
    __Finish(&g_host.In, receive, 4, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __HostEndPipes();
    __RunWorker();
    CHECK(adapter->State == USBCDC_GONE);
    __WaitForGoneFault();
    CHECK(__Stop() == OS_EOK && adapter->Receive.State == USBCDC_PIPE_CLOSED &&
          adapter->Transmit.State == USBCDC_PIPE_CLOSED);
    __Teardown();

    // A transfer failed on the bus just before the pull was known. The
    // recovery finds the pipe gone. That is a pull too, and no other fault.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    __StartRun(4);
    __Finish(&g_host.In, receive, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_NORESPONSE, 0);
    __HostEndPipes();
    __RunWorker();
    CHECK(adapter->State == USBCDC_GONE && g_errors == 0 && g_host.In.Messages == 1);
    __WaitForGoneFault();
    CHECK(__Stop() == OS_EOK && adapter->Receive.State == USBCDC_PIPE_CLOSED);
    __Teardown();
    puts("USB CDC pulled adapter: link down, a fault after 5 seconds, frames returned with the error, "
         "nothing submitted again, "
         "the stop takes the pipes for closed, also for a pull during a stop, before the start and "
         "before a recovery passed");
}

// The driver learns of a pull from the answer to a request, before any slot came
// back: from a pipe that is refused, or from a step of a recovery.
static void
__TestPullFoundByRequest(void)
{
    static const uint32_t slot = 0;
    static const uint32_t next = 1;
    UsbCdcAdapter_t*      adapter;
    int                   messages;

    // The controller driver refuses the first or the second pipe.
    for (int second = 0; second < 2; second++) {
        __Reset();
        __Setup(USBSPEED_FULL);
        adapter = __Adapter();
        if (second) {
            g_host.Out.OpenStatus = OS_ENOENT;
        } else {
            g_host.In.OpenStatus = OS_ENOENT;
        }
        CHECK(__Prepare() == OS_ENOENT && adapter->State == USBCDC_GONE);
        CHECK(g_ethernet.Faults == 0 && g_warnings == 0 && g_errors == 0);
        CHECK(g_host.Out.Opens == second);
        __HostEndPipes();
        CHECK(__Stop() == OS_EOK && __Prepare() == OS_ENOENT && g_host.In.Opens == 1);
        __Teardown();
    }

    // A frame failed on the bus. The flush of the recovery, or its endpoint
    // reset, finds the device gone. The receive slots that wait stay there.
    for (int reset = 0; reset < 2; reset++) {
        __Reset();
        __Setup(USBSPEED_FULL);
        adapter = __Adapter();
        __StartRun(8);
        CHECK(__Send(0, 100) == OS_EOK);
        __BatchEnd();
        __Finish(&g_host.Out, &slot, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_NORESPONSE, 0);
        // One receive slot comes back empty, so there is room for another one.
        __Finish(&g_host.In, &slot, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_SUCCESS, 1);
        if (reset) {
            g_host.EndpointResetStatus = OS_ENOENT;
        } else {
            g_host.Out.Open = false;
        }
        messages = g_host.In.Messages;
        __RunWorker();
        CHECK(adapter->State == USBCDC_GONE && g_ethernet.Faults == 0);
        CHECK(g_errors == 0 && g_host.In.Messages == messages);
        __HostEndPipes();
        __Teardown();
    }
    // One slot failed on the bus just before the pull and the next one tells of the
    // pull. The failed endpoint is not recovered any more.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    __StartRun(8);
    __Finish(&g_host.In, &slot, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_NORESPONSE, 0);
    __Finish(&g_host.In, &next, 1, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    messages = g_host.CallCount;
    __RunWorker();
    CHECK(adapter->State == USBCDC_GONE && g_host.CallCount == messages && g_errors == 0);
    __HostEndPipes();
    __Teardown();
    puts("USB CDC pull found by a request: a refused pipe, a flush and an endpoint reset take the adapter out of "
         "use without an error line passed");
}

// When the fault of a pulled adapter is sent, and when the clock is read for it.
static void
__TestGoneFault(void)
{
    static const uint32_t slot = 0;

    // A clock that fails at the pull, or while the fault is due: the fault is
    // sent at once.
    for (int later = 0; later < 2; later++) {
        __Reset();
        __Setup(USBSPEED_FULL);
        __StartRun(4);
        __RunWorker();
        CHECK(g_clockReads == 0);
        if (!later) {
            g_failDeadline = true;
        }
        __Finish(&g_host.In, &slot, 1, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
        __HostEndPipes();
        __RunWorker();
        g_failDeadline = false;
        if (later) {
            CHECK(g_ethernet.Faults == 0 && g_clockReads == 1);
            g_failClock = true;
            __RunWorker();
        }
        CHECK(g_ethernet.Faults == 1 && g_ethernet.FaultStatus == OS_ENOENT && g_warnings == 1);
        g_clockReads = 0;
        __RunWorker();
        CHECK(g_ethernet.Faults == 1 && g_clockReads == 0);
        __Teardown();
    }

    // The nanoseconds of the two times are compared as well: the pull is at 7.6
    // seconds, so the fault is due at 12.6 and not at 12.0.
    __Reset();
    __Setup(USBSPEED_FULL);
    __StartRun(4);
    __Finish(&g_host.In, &slot, 1, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __HostEndPipes();
    __RunWorker();
    g_nowUs = 12000000;
    __RunWorker();
    CHECK(g_ethernet.Faults == 0);
    g_nowUs = 13100000;
    __RunWorker();
    CHECK(g_ethernet.Faults == 1);
    __Teardown();
    puts("USB CDC fault of a pulled adapter: after 5 seconds, at once without a clock, "
         "no clock reading otherwise passed");
}

// Removes the adapter as the device manager does.
static oserr_t
__Remove(
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t status = OnDeviceRemove(TEST_DEVICE_ID, reason);

    CHECK(g_ethernet.LockDepth == 0 && g_eventsLockDepth == 0);
    return status;
}

// An adapter was removed. Late events and passes of the worker find nothing, and
// a new adapter with the same device ID runs.
static void
__CheckRemoved(void)
{
    struct ctt_usb_pipe_result result = { .slot = 0, .status = OS_ENOENT };
    int                        calls = g_host.CallCount;
    int                        wakes = g_workerWakes;

    CHECK(g_ethernet.Device == NULL && __Logged("USB CDC 18: the device is gone, the driver let it go"));
    __DeliverEvent(g_host.In.Id, 0, &result, 1);
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    CHECK(g_workerWakes == wakes);
    __RunWorker();
    CHECK(__Remove(DeviceRemoveGone) == OS_ENOENT && g_host.CallCount == calls);

    g_ethernet.Faults = 0;
    g_ethernet.QueuesPrepared = false;
    g_host.CallCount = 0;
    __RegisterDevice(USBSPEED_FULL, SYS_DEVICE_CONTENT_USB);
    __StartRun(4);
    CHECK(g_host.In.FifoCount == 4);
    __Teardown();
}

static void
__TestRemoved(void)
{
    static const uint32_t      receive[4] = { 0, 1, 2, 3 };
    static const enum HostCall flushes[] = { HOST_FLUSH_IN, HOST_FLUSH_OUT };
    static const enum HostCall flushOut[] = { HOST_FLUSH_OUT };
    static const enum HostCall leaving[] = {
        HOST_FLUSH_IN, HOST_CLOSE_IN, HOST_FLUSH_OUT, HOST_CLOSE_OUT, HOST_DEQUEUE_PERIODIC
    };
    UsbCdcAdapter_t* adapter;
    int              calls;

    // Never prepared. Another device is not known. Nothing is asked of a device
    // that is gone, and the buffer of the link reports is freed.
    __Reset();
    __Setup(USBSPEED_FULL);
    calls = g_host.CallCount;
    CHECK(OnDeviceRemove(TEST_DEVICE_ID + 1, DeviceRemoveGone) == OS_ENOENT && g_ethernet.Device != NULL);
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK && g_host.CallCount == calls);
    CHECK(g_host.Buffer == NULL && g_host.BufferFrees == 1);
    __CheckRemoved();

    // Prepared, and running without a result that told of the pull. One flush
    // per pipe ends its record in the controller driver. The session gets no
    // fault, as the device manager tells the client.
    for (int running = 0; running < 2; running++) {
        __Reset();
        __Setup(USBSPEED_FULL);
        if (running) {
            __StartRun(8);
        } else {
            CHECK(__Prepare() == OS_EOK);
        }
        __HostEndPipes();
        calls = g_host.CallCount;
        CHECK(__Remove(DeviceRemoveGone) == OS_EOK && __CallsAre(calls, flushes, 2));
        CHECK(g_ethernet.Faults == 0 && g_warnings == 0 && g_errors == 0 && g_host.BufferFrees == 1);
        __CheckRemoved();
    }

    // The results told of the pull before, and the fault is due. The interrupt
    // endpoint is stalled, and nobody recovers it any more.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    __StartRun(8);
    __Finish(&g_host.In, receive, 4, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    __HostEndPipes();
    __RunWorker();
    CHECK(adapter->State == USBCDC_GONE && adapter->GoneFault == USBCDC_GONE_FAULT_DUE);
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK && __CallsAre(calls, flushes, 2));
    CHECK(g_ethernet.Faults == 0 && g_warnings == 0 && g_host.PeriodicDequeues == 0);
    __CheckRemoved();

    // An open without an answer. The detach has proven that no pipe of the
    // device is mapped, so the adapter can go. There is nothing to flush.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    g_host.In.OpenStatus = OS_ETIMEOUT;
    CHECK(__Prepare() == OS_ETIMEOUT && adapter->Receive.State == USBCDC_PIPE_UNKNOWN && __Stop() == OS_ETIMEOUT);
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK && g_host.CallCount == calls);
    __CheckRemoved();

    // The flush of one pipe gets no answer. That holds nothing up. One line
    // names the pipe.
    __Reset();
    __Setup(USBSPEED_FULL);
    __StartRun(8);
    g_host.In.FlushStatus = OS_ETIMEOUT;
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK && g_host.Calls[calls] == HOST_FLUSH_IN);
    CHECK(__Logged("the pipe of the bulk IN endpoint of the pulled adapter could not be ended"));
    CHECK(g_warnings == 1 && !g_host.Out.Open);
    __HostEndPipes();
    __CheckRemoved();

    // The bus could not prove that it let go. Nothing is asked, the session is
    // told, and the controller may still write the buffer of the link reports.
    __Reset();
    __Setup(USBSPEED_FULL);
    __StartRun(8);
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveGoneBusNotStopped) == OS_EOK && g_host.CallCount == calls);
    CHECK(g_ethernet.Faults == 1 && g_ethernet.FaultStatus == OS_ENOENT && g_warnings == 1);
    CHECK(g_host.BufferFrees == 0 && g_host.Buffer != NULL);
    CHECK(__Logged("the buffer of the link reports is kept"));
    free(g_host.Buffer);
    g_host.Buffer = NULL;
    __HostEndPipes();
    g_host.Buffer = calloc(1, 64);
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    free(g_host.Buffer);
    g_host.Buffer = NULL;
    __CheckRemoved();

    // The same after the fault was sent. The session is told only once.
    __Reset();
    __Setup(USBSPEED_FULL);
    __StartRun(8);
    __Finish(&g_host.In, receive, 4, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __RunWorker();
    __WaitForGoneFault();
    CHECK(__Remove(DeviceRemoveGoneBusNotStopped) == OS_EOK && g_ethernet.Faults == 1 && g_warnings == 1);
    __HostEndPipes();
    free(g_host.Buffer);
    g_host.Buffer = NULL;
    __CheckRemoved();

    // The device is still there and is stopped. A pipe that cannot be closed
    // keeps the adapter, and the next call goes on.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    __StartRun(8);
    g_host.In.CloseStatus = OS_EBUSY;
    CHECK(__Remove(DeviceRemoveLeaving) == OS_EBUSY && g_ethernet.Device == &adapter->Ethernet && g_errors == 1);
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveLeaving) == OS_EOK && __CallsAre(calls, leaving, 5));
    CHECK(g_ethernet.Faults == 0 && g_host.BufferFrees == 1);
    __CheckRemoved();

    // A pool of the client cannot be released. The adapter stays, but no request
    // is made for its device any more, not by the worker and not by the unload.
    __Reset();
    __Setup(USBSPEED_FULL);
    adapter = __Adapter();
    __StartRun(8);
    __Finish(&g_host.In, receive, 4, OS_ENOENT, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    __RunWorker();
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    __HostEndPipes();
    g_ethernet.ReleaseStatus = OS_EBUSY;
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveGone) == OS_EBUSY && g_ethernet.Device == &adapter->Ethernet);
    CHECK(__CallsAre(calls, flushes, 2) && g_host.BufferFrees == 1);
    calls = g_host.CallCount;
    g_nowUs += 60000000;
    __RunWorker();
    CHECK(g_ethernet.Link.Carrier == 0 && g_ethernet.Faults == 0 && g_warnings == 0);
    CHECK(__Prepare() == OS_ENOENT && __Stop() == OS_EOK);
    __Teardown();
    CHECK(g_host.CallCount == calls);

    // Pulled while the stop of the client had closed one of its two pipes.
    __Reset();
    __Setup(USBSPEED_FULL);
    __StartRun(8);
    g_host.Out.FlushStatus = OS_ETIMEOUT;
    CHECK(__Stop() == OS_ETIMEOUT && !g_host.In.Open);
    __HostEndPipes();
    calls = g_host.CallCount;
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK && __CallsAre(calls, flushOut, 1));
    __CheckRemoved();
    puts("USB CDC removal: every state and reason, a pipe without an ID, a flush without an answer, a pool that "
         "cannot be released, late events, and the next adapter passed");
}

static void
__TestLink(void)
{
    static const enum HostCall recoverCalls[] = { HOST_CLEAR_HALT, HOST_ENDPOINT_RESET, HOST_RESET_PERIODIC };
    // 1000000000 bits per second in both directions.
    static const uint8_t       speed[16] = {
        0xa1, 0x2a, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0xca, 0x9a, 0x3b, 0x00, 0xca, 0x9a, 0x3b
    };
    static const struct HostEvent connected = {
        CTT_USB_TRANSFER_STATUS_SUCCESS, g_reportConnected, sizeof(g_reportConnected)
    };
    static const struct HostEvent disconnected = {
        CTT_USB_TRANSFER_STATUS_SUCCESS, g_reportDisconnected, sizeof(g_reportDisconnected)
    };
    static const struct HostEvent stall = { CTT_USB_TRANSFER_STATUS_STALL, NULL, 0 };
    UsbCdcAdapter_t*           adapter;
    int                        calls;

    // No report yet: the link is down.
    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    CHECK(g_ethernet.LinkReports == 1 && g_ethernet.Link.Carrier == 0);

    // The cable is connected. The handler stores it and wakes the worker,
    // which tells the client. The same report again changes nothing.
    g_workerWakes = 0;
    __DeliverReport(g_reportConnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(g_workerWakes == 1 && g_ethernet.LinkReports == 1);
    __RunWorker();
    CHECK(g_ethernet.LinkReports == 2 && g_ethernet.Link.Carrier == 1 && g_ethernet.Link.Speed == 0);
    __DeliverReport(g_reportConnected, 16, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(g_workerWakes == 1);
    __RunWorker();
    CHECK(g_ethernet.LinkReports == 2);

    // The bit rate, the same rate again, and the cable pulled.
    __DeliverReport(speed, 32, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(g_workerWakes == 2);
    __RunWorker();
    CHECK(g_ethernet.LinkReports == 3 && g_ethernet.Link.Speed == 1000 && g_ethernet.Link.Carrier == 1);
    CHECK(__Logged("USB CDC 18: link up, 1000 Mbit/s"));
    __DeliverReport(speed, 48, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(g_workerWakes == 2);
    __DeliverReport(g_reportDisconnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __RunWorker();
    CHECK(g_ethernet.LinkReports == 4 && g_ethernet.Link.Carrier == 0 && g_ethernet.Link.Speed == 0);

    // Events that are not for this adapter or name no packet of the buffer.
    g_workerWakes = 0;
    memcpy(g_host.Buffer + 16, g_reportConnected, 16);
    g_onEventLoop = true;
    g_usbhostEvents->transfer_status(GetGrachtClient(), NULL, TEST_TRANSFER + 1, CTT_USB_TRANSFER_STATUS_SUCCESS, 16);
    g_usbhostEvents->transfer_status(GetGrachtClient(), NULL, UUID_INVALID, CTT_USB_TRANSFER_STATUS_SUCCESS, 16);
    g_onEventLoop = false;
    __DeliverReport(NULL, 64, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __DeliverReport(NULL, 4096, CTT_USB_TRANSFER_STATUS_SUCCESS);
    // A transfer that failed without a stall is counted and nothing more.
    __DeliverReport(NULL, 16, CTT_USB_TRANSFER_STATUS_NAK);
    CHECK(g_workerWakes == 0 && adapter->Notify.FailedTransfers == 1 && !adapter->Notify.Connected);
    // A report that ends at the end of the buffer is read whole.
    __DeliverReport(g_reportConnected, 48, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(g_workerWakes == 1 && adapter->Notify.Connected);

    // The interrupt endpoint stalls. The worker clears the halt on the
    // device, resets the endpoint at the controller and starts the transfer
    // again, with the full address of the endpoint. Reports in between are
    // not read.
    __RunWorker();
    calls = g_host.CallCount;
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    CHECK(g_workerWakes == 2 && adapter->Notify.State == USBCDC_NOTIFY_STALLED);
    __DeliverReport(g_reportDisconnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(adapter->Notify.Connected);
    __RunWorker();
    CHECK(__CallsAre(calls, recoverCalls, 3) && g_host.HaltEndpoint == 0x81 && g_host.ResetEndpoint == 0x81);
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_RUNNING && g_host.PeriodicResets == 1);
    __RunWorker();
    CHECK(g_host.CallCount == calls + 3);
    __DeliverReport(g_reportDisconnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(!adapter->Notify.Connected);

    // A step of the restart fails. The next pass of the worker tries again
    // from the start.
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    g_host.ClearHaltCode = USBTRANSFERCODE_NORESPONSE;
    __RunWorker();
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_STALLED && g_host.EndpointResets == 1);
    g_host.EndpointResetStatus = OS_EBUSY;
    __RunWorker();
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_STALLED && g_host.PeriodicResets == 1);
    g_host.PeriodicResetStatus = OS_ETIMEOUT;
    __RunWorker();
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_STALLED && g_host.PeriodicResets == 2);
    calls = g_host.CallCount;
    __RunWorker();
    CHECK(__CallsAre(calls, recoverCalls, 3) && adapter->Notify.State == USBCDC_NOTIFY_RUNNING);
    CHECK(g_host.ClearHalts == 5 && g_host.EndpointResets == 4 && g_host.PeriodicResets == 3);

    // The xHCI driver has queued the transfer again with the endpoint reset
    // and answers the restart with OS_EBUSY. The transfer runs, reports are
    // read and nothing is tried again.
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_STALLED);
    g_host.PeriodicResetStatus = OS_EBUSY;
    calls = g_host.CallCount;
    __RunWorker();
    CHECK(__CallsAre(calls, recoverCalls, 3) && adapter->Notify.State == USBCDC_NOTIFY_RUNNING);
    CHECK(g_host.ClearHalts == 6 && g_host.EndpointResets == 5 && g_host.PeriodicResets == 4);
    __DeliverReport(g_reportConnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(adapter->Notify.Connected);
    __RunWorker();
    CHECK(g_host.CallCount == calls + 3 && g_ethernet.Link.Carrier == 1);

    // An earlier reset worked but its answer came too late. The controller
    // driver says that the endpoint runs with the transfer pending. The
    // restart is asked for all the same, and the recovery ends.
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    g_host.EndpointResetStatus = OS_EINPROGRESS;
    g_host.PeriodicResetStatus = OS_EBUSY;
    calls = g_host.CallCount;
    __RunWorker();
    CHECK(__CallsAre(calls, recoverCalls, 3) && adapter->Notify.State == USBCDC_NOTIFY_RUNNING);
    __DeliverReport(g_reportDisconnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(!adapter->Notify.Connected);
    __DeliverReport(g_reportConnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __RunWorker();
    CHECK(g_host.CallCount == calls + 3 && g_ethernet.Link.Carrier == 1);

    // The transfer runs again before the recovery is over. A report that
    // arrives during the restart or during the endpoint reset is read, and
    // the client is told in the same pass.
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    g_host.DuringPeriodicReset = &disconnected;
    g_host.PeriodicResetStatus = OS_EBUSY;
    __RunWorker();
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_RUNNING && g_host.DuringPeriodicReset == NULL);
    CHECK(!adapter->Notify.Connected && g_ethernet.Link.Carrier == 0);
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    g_host.DuringEndpointReset = &connected;
    g_host.PeriodicResetStatus = OS_EBUSY;
    __RunWorker();
    CHECK(adapter->Notify.State == USBCDC_NOTIFY_RUNNING && g_host.DuringEndpointReset == NULL);
    CHECK(adapter->Notify.Connected && g_ethernet.Link.Carrier == 1);

    // The endpoint stalls again during the restart. The worker is woken, and
    // its next pass recovers the endpoint once more.
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
    g_host.DuringPeriodicReset = &stall;
    g_host.PeriodicResetStatus = OS_EBUSY;
    g_workerWakes = 0;
    calls = g_host.CallCount;
    __RunWorker();
    CHECK(__CallsAre(calls, recoverCalls, 3) && adapter->Notify.State == USBCDC_NOTIFY_STALLED);
    CHECK(g_workerWakes == 1);
    calls = g_host.CallCount;
    __RunWorker();
    CHECK(__CallsAre(calls, recoverCalls, 3) && adapter->Notify.State == USBCDC_NOTIFY_RUNNING);
    __Teardown();
    CHECK(g_host.PeriodicDequeues == 1);

    // A stop in the middle of a recovery takes the transfer back. The state
    // is set by hand, as nothing here can stop the driver between two steps.
    __Reset();
    __Setup(USBSPEED_HIGH);
    __Adapter()->Notify.State = USBCDC_NOTIFY_RECOVERING;
    __Teardown();
    CHECK(g_host.PeriodicDequeues == 1 && g_host.BufferFrees == 1);
    puts("USB CDC link: connection and speed reports reach the client once per change, foreign and failed "
         "transfers are skipped, a stalled interrupt endpoint is restarted and events during the restart are read passed");
}

static void
__TestModule(void)
{
    struct gracht_message message = { .client = 9 };
    UsbCdcAdapter_t*      adapter;
    UsbDevice_t*          device;
    int                   waits;

    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();

    // The device manager asks what the device is: a network adapter, and
    // only the device this driver has.
    ctt_driver_get_device_protocols_invocation(&message, TEST_DEVICE_ID);
    CHECK(g_protocolEvents == 1);
    ctt_driver_get_device_protocols_invocation(&message, TEST_DEVICE_ID + 1);
    CHECK(g_protocolEvents == 1 && g_ethernet.LockDepth == 0);
    g_ioctlStatus = OS_EOK;
    ctt_driver_ioctl_invocation(&message, TEST_DEVICE_ID, 1, NULL, 0);
    CHECK(g_ioctlStatus == OS_ENOTSUPPORTED && OnEvent(NULL) == OS_ENOTSUPPORTED);

    // The worker waits for work with a deadline, and without one when the
    // clock cannot be read. Work that is pending skips the wait.
    waits = g_workerWaits;
    __RunWorker();
    CHECK(g_workerWaits == waits + 1);
    g_failDeadline = true;
    __RunWorker();
    CHECK(g_workerWaits == waits + 2 && g_warnings == 1);
    g_failDeadline = false;
    __DeliverReport(g_reportConnected, 0, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __RunWorker();
    CHECK(g_workerWaits == waits + 2 && g_ethernet.Link.Carrier == 1);

    // The module is unloaded with a run under way: the run is stopped, the
    // periodic transfer is taken back and the adapter is freed.
    __StartRun(8);
    CHECK(__Send(0, 100) == OS_EOK);
    __BatchEnd();
    __Teardown();
    CHECK(g_host.In.Flushes == 1 && g_host.In.Closes == 1 && g_host.Out.Closes == 1);
    CHECK(g_host.PeriodicDequeues == 1 && g_host.BufferFrees == 1 && g_jobSleeps == 0);

    // The periodic transfer cannot be taken back: the controller may still
    // write into its buffer, which is therefore not freed.
    __Reset();
    __Setup(USBSPEED_HIGH);
    g_host.DequeueStatus = OS_ETIMEOUT;
    OnUnload();
    CHECK(g_ethernet.Device == NULL && g_host.BufferFrees == 0 && g_host.Buffer != NULL && g_warnings == 1);
    free(g_host.Buffer);
    g_host.Buffer = NULL;

    // An open that got no answer: the controller driver may have mapped the
    // pool, and without the ID of the pipe it cannot be closed. The stop
    // must fail every time, as the pool may never be given up.
    __Reset();
    __Setup(USBSPEED_HIGH);
    adapter = __Adapter();
    device = adapter->Device;
    g_host.In.OpenStatus = OS_ETIMEOUT;
    CHECK(__Prepare() == OS_ETIMEOUT && adapter->Receive.State == USBCDC_PIPE_UNKNOWN);
    CHECK(__Stop() == OS_ETIMEOUT && __Stop() == OS_ETIMEOUT && g_host.In.Flushes == 0 && g_host.In.Closes == 0);
    // A second open of the endpoint is not tried either.
    CHECK(__Prepare() == OS_EBUSY && g_host.In.Opens == 1 && g_host.Out.Opens == 0);

    // The unload tries three times, one second apart, says how many
    // adapters are left and ends. The adapter keeps its memory.
    g_errors = 0;
    OnUnload();
    CHECK(g_jobSleeps == 2 && g_errors == 1 && g_ethernet.Device != NULL);
    CHECK(__Logged("USB CDC unload: 1 adapters could not be stopped"));
    CHECK(g_host.PeriodicDequeues == 0 && g_host.Buffer != NULL);
    // A removal that waits for the lock can still come. It frees the buffer, so
    // the pool of the buffer must be there.
    CHECK(g_poolCleanups == 0);

    // The process would end here. The test frees what the driver rightly
    // kept, so the leak check stays quiet.
    free(g_host.Buffer);
    g_host.Buffer = NULL;
    free(device->Base.Identification.Description);
    free(device->Base.Identification.Manufacturer);
    free(device->Base.Identification.Product);
    free(device->Base.Identification.Revision);
    free(device->Base.Identification.Serial);
    free(device);
    free(adapter);
    puts("USB CDC module: protocol query, worker waits, unload with a run under way, a transfer or a pipe "
         "that cannot be taken back keeps its memory passed");
}
