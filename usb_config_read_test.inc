// Tests for the configuration descriptor code of libusb: the walk over raw
// descriptor bytes, the parser with input a broken device could send, the read
// of a configuration by its position, and SET_INTERFACE.
//
// The two configurations below follow QEMU's usb-net device: the first one is
// RNDIS with configuration value 2, the second one is CDC-ECM with
// configuration value 1.
#define TEST_CDC_CS_INTERFACE 0x24

static const uint8_t g_rndisConfig[] = {
    // Configuration: total length 32, 1 interface, configuration value 2.
    9, USB_DESCRIPTOR_CONFIG, 32, 0, 1, 2, 0, 0xC0, 0x32,
    // Interface 0: communications class, abstract control, vendor protocol.
    9, USB_DESCRIPTOR_INTERFACE, 0, 0, 2, 0x02, 0x02, 0xFF, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x82, 0x02, 0x40, 0x00, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x02, 0x02, 0x40, 0x00, 0,
};

static const uint8_t g_ecmConfig[] = {
    // Configuration: total length 80, 2 interfaces, configuration value 1.
    9, USB_DESCRIPTOR_CONFIG, 80, 0, 2, 1, 0, 0xC0, 0x32,
    // Interface 0: communications class, Ethernet control model, 1 endpoint.
    9, USB_DESCRIPTOR_INTERFACE, 0, 0, 1, 0x02, 0x06, 0x00, 0,
    // CDC header, CDC union (control interface 0, data interface 1) and the
    // CDC Ethernet descriptor (MAC string 5, segment size 1514).
    5, TEST_CDC_CS_INTERFACE, 0x00, 0x10, 0x01,
    5, TEST_CDC_CS_INTERFACE, 0x06, 0, 1,
    13, TEST_CDC_CS_INTERFACE, 0x0F, 5, 0, 0, 0, 0, 0xEA, 0x05, 0, 0, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x81, 0x03, 0x10, 0x00, 9,
    // Interface 1, setting 0: data class, no endpoints.
    9, USB_DESCRIPTOR_INTERFACE, 1, 0, 0, 0x0A, 0x00, 0x00, 0,
    // Interface 1, setting 1: data class, bulk IN and bulk OUT.
    9, USB_DESCRIPTOR_INTERFACE, 1, 1, 2, 0x0A, 0x00, 0x00, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x82, 0x02, 0x40, 0x00, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x02, 0x02, 0x40, 0x00, 0,
};

// Returns a heap copy of exactly length bytes, so that a read past the end
// is seen by the address sanitizer.
static uint8_t*
__HeapCopy(
    _In_ const uint8_t* bytes,
    _In_ size_t         length)
{
    uint8_t* copy = malloc(length);

    CHECK(copy != NULL);
    memcpy(copy, bytes, length);
    return copy;
}

static void
__TestDescriptorWalk(void)
{
    static const uint8_t  types[] = {
        USB_DESCRIPTOR_CONFIG, USB_DESCRIPTOR_INTERFACE, TEST_CDC_CS_INTERFACE,
        TEST_CDC_CS_INTERFACE, TEST_CDC_CS_INTERFACE, USB_DESCRIPTOR_ENDPOINT,
        USB_DESCRIPTOR_INTERFACE, USB_DESCRIPTOR_INTERFACE, USB_DESCRIPTOR_ENDPOINT,
        USB_DESCRIPTOR_ENDPOINT
    };
    usb_descriptor_walk_t walk;
    const uint8_t*        descriptor;
    uint8_t*              bytes;
    unsigned int          count = 0;

    // The whole configuration: ten descriptors in order, each inside the bytes.
    CHECK(sizeof(g_ecmConfig) == 80);
    bytes = __HeapCopy(g_ecmConfig, sizeof(g_ecmConfig));
    UsbDescriptorWalkStart(&walk, bytes, sizeof(g_ecmConfig));
    while ((descriptor = UsbDescriptorWalkNext(&walk)) != NULL) {
        CHECK(count < sizeof(types));
        CHECK(descriptor >= bytes && descriptor + descriptor[0] <= bytes + sizeof(g_ecmConfig));
        CHECK(descriptor[1] == types[count]);
        // The third class descriptor is the Ethernet descriptor with the
        // segment size 1514 in bytes 8 and 9.
        if (count == 4) {
            CHECK(descriptor[0] == 13 && descriptor[2] == 0x0F);
            CHECK((descriptor[8] | (descriptor[9] << 8)) == 1514);
        }
        count++;
    }
    CHECK(count == sizeof(types));
    CHECK(UsbDescriptorWalkNext(&walk) == NULL);
    free(bytes);

    // Cut in the middle of the Ethernet descriptor (9 + 9 + 5 + 5 + 6 bytes):
    // the walk gives the four whole descriptors and stops for good.
    bytes = __HeapCopy(g_ecmConfig, 34);
    UsbDescriptorWalkStart(&walk, bytes, 34);
    for (count = 0; UsbDescriptorWalkNext(&walk) != NULL; count++);
    CHECK(count == 4);
    CHECK(UsbDescriptorWalkNext(&walk) == NULL);
    free(bytes);

    // A length of zero or one cannot hold the two header bytes. The bytes
    // after it are zero when a device sent less than it announced.
    bytes = calloc(1, 32);
    CHECK(bytes != NULL);
    memcpy(bytes, g_ecmConfig, 18);
    UsbDescriptorWalkStart(&walk, bytes, 32);
    for (count = 0; UsbDescriptorWalkNext(&walk) != NULL; count++);
    CHECK(count == 2);
    bytes[18] = 1;
    UsbDescriptorWalkStart(&walk, bytes, 32);
    for (count = 0; UsbDescriptorWalkNext(&walk) != NULL; count++);
    CHECK(count == 2);
    free(bytes);

    // One byte left over is not a descriptor, and neither are no bytes.
    bytes = __HeapCopy(g_ecmConfig, 10);
    UsbDescriptorWalkStart(&walk, bytes, 10);
    CHECK(UsbDescriptorWalkNext(&walk) == bytes);
    CHECK(UsbDescriptorWalkNext(&walk) == NULL);
    UsbDescriptorWalkStart(&walk, bytes, 0);
    CHECK(UsbDescriptorWalkNext(&walk) == NULL);
    free(bytes);
    puts("USB descriptor walk: whole configuration, cut descriptor, zero and one byte lengths passed");
}

static void
__TestEcmConfiguration(void)
{
    usb_device_configuration_t configuration;
    usb_device_interface_t*    interface;
    uint8_t*                   bytes = __HeapCopy(g_ecmConfig, sizeof(g_ecmConfig));

    CHECK(ParseConfigurationDescriptor(bytes, sizeof(g_ecmConfig), &configuration) == OS_EOK);
    CHECK(configuration.base.ConfigurationValue == 1 && configuration.base.NumInterfaces == 2);

    // The class descriptors between the control interface and its endpoint
    // do not take the place of that endpoint.
    interface = &configuration.interfaces[0];
    CHECK(interface->settings_count == 1);
    CHECK(interface->settings[0].base.Class == 0x02 && interface->settings[0].base.Subclass == 0x06);
    CHECK(interface->settings[0].endpoints[0].Address == 0x81);
    CHECK(interface->settings[0].endpoints[0].Interval == 9);

    // The data interface has an empty setting 0 and the bulk pair in setting 1.
    interface = &configuration.interfaces[1];
    CHECK(interface->settings_count == 2);
    CHECK(interface->settings[0].base.NumEndpoints == 0 && interface->settings[0].endpoints == NULL);
    CHECK(interface->settings[1].base.Class == 0x0A && interface->settings[1].base.NumEndpoints == 2);
    CHECK(interface->settings[1].endpoints[0].Address == 0x82);
    CHECK(interface->settings[1].endpoints[1].Address == 0x02);
    CHECK((interface->settings[1].endpoints[1].MaxPacketSize & 0x7FF) == 64);
    UsbFreeConfigDescriptor(&configuration);
    free(bytes);
    puts("USB configuration: CDC-ECM with class descriptors and an empty data setting passed");
}

// Parse a changed copy of the ECM configuration. The copy has exactly the
// given length on the heap.
static oserr_t
__ParseChanged(
    _In_  const uint8_t*              source,
    _In_  size_t                      length,
    _In_  size_t                      changeOffset,
    _In_  uint8_t                     changeValue,
    _Out_ usb_device_configuration_t* configuration)
{
    uint8_t* bytes = __HeapCopy(source, length);
    oserr_t  oserr;

    bytes[changeOffset] = changeValue;
    oserr = ParseConfigurationDescriptor(bytes, length, configuration);
    free(bytes);
    return oserr;
}

static void
__TestBrokenConfigurations(void)
{
    usb_device_configuration_t configuration;

    // Fewer bytes than a configuration descriptor: refused, nothing to free.
    CHECK(__ParseChanged(g_ecmConfig, 8, 0, 9, &configuration) == OS_EINVALPARAMS);
    CHECK(configuration.interfaces == NULL);
    UsbFreeConfigDescriptor(&configuration);

    // No interfaces: accepted and empty.
    CHECK(__ParseChanged(g_ecmConfig, 9, 4, 0, &configuration) == OS_EOK);
    CHECK(configuration.interfaces == NULL);
    UsbFreeConfigDescriptor(&configuration);

    // The data interface claims number 7 of 2 (byte 2 of the interface
    // descriptor at offset 57). It is skipped together with its two endpoints
    // and interface 1 keeps its empty first setting.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 57 + 2, 7, &configuration) == OS_EOK);
    CHECK(configuration.interfaces[0].settings[0].endpoints[0].Address == 0x81);
    CHECK(configuration.interfaces[1].settings_count == 1);
    CHECK(configuration.interfaces[1].settings[0].base.Length == 9);
    CHECK(configuration.interfaces[1].settings[0].endpoints == NULL);
    UsbFreeConfigDescriptor(&configuration);

    // Setting 1 of the data interface announces one endpoint (byte 4) and two
    // follow. Only the first is kept.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 57 + 4, 1, &configuration) == OS_EOK);
    CHECK(configuration.interfaces[1].settings[1].base.NumEndpoints == 1);
    CHECK(configuration.interfaces[1].settings[1].endpoints[0].Address == 0x82);
    UsbFreeConfigDescriptor(&configuration);

    // An endpoint descriptor before the first interface belongs to nothing.
    // Here the first interface descriptor is turned into a 9-byte endpoint.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 9 + 1, USB_DESCRIPTOR_ENDPOINT,
        &configuration) == OS_EOK);
    CHECK(configuration.interfaces[0].settings_count == 1);
    CHECK(configuration.interfaces[0].settings[0].base.Length == 0);
    CHECK(configuration.interfaces[0].settings[0].endpoints == NULL);
    CHECK(configuration.interfaces[1].settings[1].endpoints[1].Address == 0x02);
    UsbFreeConfigDescriptor(&configuration);

    // Setting 1 of the data interface is renamed to setting 0 (byte 3), which
    // was described already. The first description, without endpoints, stays.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 57 + 3, 0, &configuration) == OS_EOK);
    CHECK(configuration.interfaces[1].settings_count == 1);
    CHECK(configuration.interfaces[1].settings[0].base.NumEndpoints == 0);
    CHECK(configuration.interfaces[1].settings[0].endpoints == NULL);
    UsbFreeConfigDescriptor(&configuration);

    // wTotalLength (byte 2) says 48, which ends before the data interface.
    // The bytes after it are not part of the configuration.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 2, 48, &configuration) == OS_EOK);
    CHECK(configuration.interfaces[0].settings[0].endpoints[0].Address == 0x81);
    CHECK(configuration.interfaces[1].settings_count == 1);
    CHECK(configuration.interfaces[1].settings[0].base.Length == 0);
    UsbFreeConfigDescriptor(&configuration);

    // wTotalLength says 200 and 80 bytes were read. The parser stays in the 80.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 2, 200, &configuration) == OS_EOK);
    CHECK(configuration.interfaces[1].settings[1].endpoints[1].Address == 0x02);
    UsbFreeConfigDescriptor(&configuration);

    // The last endpoint descriptor claims 9 bytes with 7 left. It is not read.
    CHECK(__ParseChanged(g_ecmConfig, sizeof(g_ecmConfig), 73, 9, &configuration) == OS_EOK);
    CHECK(configuration.interfaces[1].settings[1].endpoints[0].Address == 0x82);
    CHECK(configuration.interfaces[1].settings[1].endpoints[1].Length == 0);
    UsbFreeConfigDescriptor(&configuration);

    // Freeing twice, and freeing a zeroed configuration, is harmless.
    UsbFreeConfigDescriptor(&configuration);
    memset(&configuration, 0, sizeof(configuration));
    UsbFreeConfigDescriptor(&configuration);
    puts("USB configuration: short input, wrong interface number, extra and stray endpoints, "
         "repeated setting and wrong total lengths passed");
}

// A device with the RNDIS configuration at position 0 and the ECM
// configuration at position 1. Every control request is recorded.
#define TEST_PACKET_MAX 8

static struct {
    usb_packet_t Packets[TEST_PACKET_MAX];
    unsigned int PacketCount;
    uint16_t     TotalLengthOverride; // Sent as wTotalLength of position 1 when not 0.
    uint8_t      TypeOverride;        // Sent as bDescriptorType of position 1 when not 0.
} g_twoConfigDevice;

static void
__TwoConfigDevice(
    _In_ const usb_packet_t* packet,
    _In_ uint8_t*            data)
{
    const uint8_t* source;
    size_t         sourceLength;

    CHECK(g_twoConfigDevice.PacketCount < TEST_PACKET_MAX);
    g_twoConfigDevice.Packets[g_twoConfigDevice.PacketCount++] = *packet;
    g_receivedBytes = 0;
    if (packet->Type != USBPACKET_TYPE_GET_DESC) {
        return;
    }

    // The configuration is named by the low byte of wValue. wIndex is zero
    // for a configuration descriptor.
    CHECK(packet->Direction == USBPACKET_DIRECTION_IN);
    CHECK(packet->ValueHi == USB_DESCRIPTOR_CONFIG && packet->Index == 0);
    CHECK(packet->ValueLo < 2);
    source       = packet->ValueLo == 0 ? g_rndisConfig : g_ecmConfig;
    sourceLength = packet->ValueLo == 0 ? sizeof(g_rndisConfig) : sizeof(g_ecmConfig);

    g_receivedBytes = packet->Length < sourceLength ? packet->Length : (unsigned int)sourceLength;
    memcpy(data, source, g_receivedBytes);
    if (packet->ValueLo == 1 && g_twoConfigDevice.TotalLengthOverride != 0) {
        data[2] = (uint8_t)(g_twoConfigDevice.TotalLengthOverride & 0xFF);
        data[3] = (uint8_t)(g_twoConfigDevice.TotalLengthOverride >> 8);
    }
    if (packet->ValueLo == 1 && g_twoConfigDevice.TypeOverride != 0) {
        data[1] = g_twoConfigDevice.TypeOverride;
    }
}

static void
__TestConfigurationRead(void)
{
    usb_device_context_t       device = { .device_mps = 64 };
    usb_device_configuration_t configuration;
    enum USBTransferCode       result;
    uint8_t*                   bytes;
    uint16_t                   length;

    CHECK(UsbInitialize() == OS_EOK);
    g_usbStatus  = OS_EOK;
    g_usbResult  = CTT_USB_TRANSFER_STATUS_SUCCESS;
    g_packetHook = __TwoConfigDevice;

    // Position 1 while position 0 is selected: the header first, then all
    // 80 bytes, both for position 1. The length kept in the context belongs
    // to the selected configuration and stays untouched.
    result = UsbGetConfigDescriptorBytes(&device, 1, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_SUCCESS && length == sizeof(g_ecmConfig));
    CHECK(memcmp(bytes, g_ecmConfig, sizeof(g_ecmConfig)) == 0);
    CHECK(g_twoConfigDevice.PacketCount == 2);
    CHECK(g_twoConfigDevice.Packets[0].ValueLo == 1 && g_twoConfigDevice.Packets[0].Length == 9);
    CHECK(g_twoConfigDevice.Packets[1].ValueLo == 1 && g_twoConfigDevice.Packets[1].Length == 80);
    CHECK(device.configuration_length == 0);
    free(bytes);

    // Position 1 selected: the first read stores the length, the second one
    // needs no header.
    device.configuration_index = 1;
    g_twoConfigDevice.PacketCount = 0;
    result = UsbGetConfigDescriptorBytes(&device, 1, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_SUCCESS && g_twoConfigDevice.PacketCount == 2);
    CHECK(device.configuration_length == sizeof(g_ecmConfig));
    free(bytes);
    result = UsbGetConfigDescriptorBytes(&device, 1, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_SUCCESS && g_twoConfigDevice.PacketCount == 3);
    CHECK(g_twoConfigDevice.Packets[2].ValueLo == 1 && g_twoConfigDevice.Packets[2].Length == 80);
    CHECK(length == sizeof(g_ecmConfig) && memcmp(bytes, g_ecmConfig, length) == 0);
    free(bytes);

    // Position 0 must not be read with the stored length of position 1.
    g_twoConfigDevice.PacketCount = 0;
    result = UsbGetConfigDescriptorBytes(&device, 0, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_SUCCESS && length == sizeof(g_rndisConfig));
    CHECK(memcmp(bytes, g_rndisConfig, sizeof(g_rndisConfig)) == 0);
    CHECK(g_twoConfigDevice.PacketCount == 2);
    CHECK(g_twoConfigDevice.Packets[0].ValueLo == 0 && g_twoConfigDevice.Packets[0].Length == 9);
    CHECK(g_twoConfigDevice.Packets[1].ValueLo == 0 && g_twoConfigDevice.Packets[1].Length == 32);
    CHECK(device.configuration_length == sizeof(g_ecmConfig));
    free(bytes);

    // The parsed forms: the selected configuration is ECM, position 0 is RNDIS.
    CHECK(UsbGetActiveConfigDescriptor(&device, &configuration) == USBTRANSFERCODE_SUCCESS);
    CHECK(configuration.base.ConfigurationValue == 1);
    CHECK(configuration.interfaces[0].settings[0].base.Subclass == 0x06);
    UsbFreeConfigDescriptor(&configuration);
    CHECK(UsbGetConfigDescriptor(&device, 0, &configuration) == USBTRANSFERCODE_SUCCESS);
    CHECK(configuration.base.ConfigurationValue == 2);
    CHECK(configuration.interfaces[0].settings[0].base.Protocol == 0xFF);
    UsbFreeConfigDescriptor(&configuration);

    // A position that does not fit in the request is refused without one.
    g_twoConfigDevice.PacketCount = 0;
    CHECK(UsbGetConfigDescriptor(&device, 256, &configuration) == USBTRANSFERCODE_INVALID);
    CHECK(UsbGetConfigDescriptor(&device, -1, &configuration) == USBTRANSFERCODE_INVALID);
    CHECK(g_twoConfigDevice.PacketCount == 0 && configuration.interfaces == NULL);

    // A header with a total length below its own 9 bytes, or of another
    // descriptor type, ends the read after the header.
    device.configuration_length = 0;
    g_twoConfigDevice.TotalLengthOverride = 4;
    result = UsbGetConfigDescriptorBytes(&device, 1, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_INVALID && bytes == NULL && length == 0);
    CHECK(g_twoConfigDevice.PacketCount == 1 && device.configuration_length == 0);
    g_twoConfigDevice.TotalLengthOverride = 0;
    g_twoConfigDevice.TypeOverride = USB_DESCRIPTOR_DEVICE;
    result = UsbGetConfigDescriptorBytes(&device, 1, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_INVALID && bytes == NULL);
    g_twoConfigDevice.TypeOverride = 0;

    // The device announces 200 bytes and sends 80. The rest is zero and the
    // parser ends at the first zero length.
    g_twoConfigDevice.TotalLengthOverride = 200;
    CHECK(UsbGetActiveConfigDescriptor(&device, &configuration) == USBTRANSFERCODE_SUCCESS);
    CHECK(device.configuration_length == 200);
    CHECK(configuration.interfaces[1].settings[1].endpoints[1].Address == 0x02);
    UsbFreeConfigDescriptor(&configuration);
    g_twoConfigDevice.TotalLengthOverride = 0;

    // A failed read gives no bytes.
    g_usbResult = CTT_USB_TRANSFER_STATUS_STALL;
    device.configuration_length = 0;
    result = UsbGetConfigDescriptorBytes(&device, 1, &bytes, &length);
    CHECK(result == USBTRANSFERCODE_STALL && bytes == NULL && length == 0);
    CHECK(UsbGetActiveConfigDescriptor(&device, &configuration) == USBTRANSFERCODE_STALL);
    CHECK(configuration.interfaces == NULL);
    g_usbResult = CTT_USB_TRANSFER_STATUS_SUCCESS;

    // SET_INTERFACE goes to the interface: the setting in wValue, the
    // interface number in wIndex, no data.
    g_twoConfigDevice.PacketCount = 0;
    CHECK(UsbSetInterface(&device, 1, 3) == USBTRANSFERCODE_SUCCESS);
    CHECK(g_twoConfigDevice.PacketCount == 1);
    CHECK(g_twoConfigDevice.Packets[0].Direction == USBPACKET_DIRECTION_INTERFACE);
    CHECK(g_twoConfigDevice.Packets[0].Type == USBPACKET_TYPE_SET_INTERFACE);
    CHECK(g_twoConfigDevice.Packets[0].ValueLo == 3 && g_twoConfigDevice.Packets[0].ValueHi == 0);
    CHECK(g_twoConfigDevice.Packets[0].Index == 1 && g_twoConfigDevice.Packets[0].Length == 0);

    g_packetHook = NULL;
    UsbCleanup();
    puts("USB configuration read: position in wValue, stored length of the selected configuration only, "
         "header checks, short answer, failed read and SET_INTERFACE passed");
}
