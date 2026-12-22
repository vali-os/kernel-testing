// Parse the configuration descriptor of a SuperSpeed storage device with two
// settings on interface 0: setting 0 is Bulk-Only (2 endpoints), setting 1 is
// UAS (4 endpoints). Each SuperSpeed endpoint descriptor is followed by an
// endpoint companion descriptor (6 bytes, type 0x30) that the parser skips.
static const uint8_t g_superSpeedConfig[] = {
    // Configuration: 9 bytes, total length 105, 1 interface.
    9, USB_DESCRIPTOR_CONFIG, 105, 0, 1, 1, 0, 0x80, 0x32,
    // Interface 0, setting 0: Bulk-Only, 2 endpoints.
    9, USB_DESCRIPTOR_INTERFACE, 0, 0, 2, 0x08, 0x06, 0x50, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x81, 0x02, 0x00, 0x04, 0,
    6, 0x30, 15, 0, 0, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x02, 0x02, 0x00, 0x04, 0,
    6, 0x30, 15, 0, 0, 0,
    // Interface 0, setting 1: UAS, 4 endpoints.
    9, USB_DESCRIPTOR_INTERFACE, 0, 1, 4, 0x08, 0x06, 0x62, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x01, 0x02, 0x00, 0x04, 0,
    6, 0x30, 0, 0, 0, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x82, 0x02, 0x00, 0x04, 0,
    6, 0x30, 15, 5, 0, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x83, 0x02, 0x00, 0x04, 0,
    6, 0x30, 15, 5, 0, 0,
    7, USB_DESCRIPTOR_ENDPOINT, 0x04, 0x02, 0x00, 0x04, 0,
    6, 0x30, 15, 5, 0, 0,
};

static void
__TestSuperSpeedConfiguration(void)
{
    usb_device_configuration_t   configuration = { 0 };
    usb_device_interface_t*      interface;
    usb_endpoint_descriptor_t*   endpoint;
    _Alignas(8) uint8_t          bytes[sizeof(g_superSpeedConfig)];

    CHECK(sizeof(g_superSpeedConfig) == 105);
    memcpy(bytes, g_superSpeedConfig, sizeof(bytes));
    CHECK(ParseConfigurationDescriptor(bytes, sizeof(bytes), &configuration) == OS_EOK);

    // Both settings belong to interface 0, which is the only interface entry.
    interface = &configuration.interfaces[0];
    CHECK(interface->settings_count == 2);
    CHECK(interface->settings[0].base.NumEndpoints == 2);
    CHECK(interface->settings[1].base.AlternativeSetting == 1);
    CHECK(interface->settings[1].base.NumEndpoints == 4);
    CHECK(interface->settings[1].base.Protocol == 0x62);

    // A SuperSpeed bulk endpoint is 1024 bytes, and the companion descriptors
    // do not take the place of the endpoint that follows them.
    endpoint = &interface->settings[0].endpoints[1];
    CHECK(endpoint->Address == 0x02 && USB_ENDPOINT_MPS(endpoint) == 1024);
    endpoint = &interface->settings[1].endpoints[3];
    CHECK(endpoint->Address == 0x04 && USB_ENDPOINT_MPS(endpoint) == 1024);
    UsbFreeConfigDescriptor(&configuration);
    puts("USB configuration: SuperSpeed companions skipped, 1024-byte bulk endpoints, second setting of one interface passed");
}
