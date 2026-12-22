// Exercise the real control request and completion path with a controlled RPC reply.
// The control buffer is passed to the host as a grant token on the pool SHM
// (handle 7). The RPC doubles locate the setup packet through that token.
static enum ctt_usb_transfer_status g_usbResult;
static oserr_t g_usbStatus;
static bool g_replyReady;
static unsigned int g_receivedBytes;
static unsigned int g_tokens;
static unsigned int g_revokes;
static const uint8_t g_descriptorBytes[8] = { 18, 1, 0x10, 1, 0, 0, 0, 8 };

// When set, the fake host controller hands every control request to this
// function in place of answering with g_descriptorBytes. The function fills
// the data stage and sets g_receivedBytes.
static void (*g_packetHook)(const usb_packet_t* packet, uint8_t* data);

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

uuid_t
OSProcessCurrentID(void)
{
    return 1;
}

size_t
MemoryPageSize(void)
{
    return 4096;
}

oserr_t
OSGrantTokenCreate(
    _In_  uuid_t                     id,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              token)
{
    // One token per transfer, and the previous one must already be revoked.
    CHECK(id == 7 && g_tokens == g_revokes);
    CHECK(options->ResourceType == GrantTokenResourceTypeSHM);
    g_tokens++;
    *token = (GrantToken_t) { .Version = GRANT_TOKEN_VERSION, .ControlHandleID = 9,
        .ExportGlobalHandleID = 9, .Options = *options };
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(
    _In_ uuid_t id)
{
    CHECK(id == 9 && g_tokens == g_revokes + 1);
    g_revokes++;
    return OS_EOK;
}

int
ctt_usbhost_queue(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    const uuid_t                    processId,
    const uuid_t                    deviceId,
    const uuid_t                    transferId,
    const struct ctt_usb_transfer*  transfer)
{
    USBTransfer_t  request;
    SHMTransfer_t  buffer;
    usb_packet_t*  packet;
    uint8_t*       data;
    size_t         offset;

    // Control transfers carry the setup packet followed by the data stage.
    CHECK(__FromUSBTransfer(transfer, &request, &buffer) == OS_EOK);
    CHECK(request.Type == USBTRANSFER_TYPE_CONTROL);
    offset = buffer.Token.Options.Data.SHM.Offset + buffer.RelativeOffset;
    CHECK(offset + request.Length <= sizeof(g_bytes));
    packet = (usb_packet_t*)(g_bytes + offset);
    data = g_bytes + offset + sizeof(usb_packet_t);
    CHECK(packet->Length == request.Length - sizeof(usb_packet_t));
    if (g_packetHook != NULL) {
        g_replyReady = false;
        g_packetHook(packet, data);
        CHECK(g_receivedBytes <= packet->Length);
        return 0;
    }
    CHECK(g_receivedBytes <= packet->Length);
    g_replyReady = false;
    memcpy(data, g_descriptorBytes, g_receivedBytes);
    return 0;
}

int
ctt_usbhost_queue_result(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    oserr_t*                        status_out,
    enum ctt_usb_transfer_status*   result_out,
    size_t*                         bytesTransferred_out)
{
    *status_out = g_usbStatus;
    *result_out = g_usbResult;
    *bytesTransferred_out = sizeof(usb_packet_t) + g_receivedBytes;
    g_replyReady = true;
    return 0;
}

// Control transfers are never periodic.
int
ctt_usbhost_queue_periodic(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    const uuid_t                    processId,
    const uuid_t                    deviceId,
    const uuid_t                    transferId,
    const struct ctt_usb_transfer*  transfer)
{
    CHECK(false);
    return -1;
}

int
ctt_usbhost_queue_periodic_result(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    oserr_t*                        status_out)
{
    CHECK(false);
    return -1;
}

int
gracht_client_await(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    unsigned int                    flags)
{
    return 0;
}

// Control requests wait with a time limit. Here every answer arrives in time,
// so no request is cancelled.
int
gracht_client_await_timeout(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    unsigned int                    flags,
    uint32_t                        timeoutMs)
{
    CHECK(flags == GRACHT_AWAIT_ASYNC && timeoutMs == USB_CONTROL_TIMEOUT_MS);
    return 0;
}

int
ctt_usbhost_dequeue(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    const uuid_t                    processId,
    const uuid_t                    deviceId,
    const uuid_t                    transferId)
{
    CHECK(false);
    return -1;
}

int
ctt_usbhost_dequeue_result(
    gracht_client_t*                client,
    struct gracht_message_context*  context,
    oserr_t*                        status_out)
{
    CHECK(false);
    return -1;
}

int
gracht_client_get_status(
    gracht_client_t*                client,
    struct gracht_message_context*  context)
{
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(
    gracht_client_t*                client,
    struct gracht_message_context*  context)
{
    // Requests always complete in this test, so none is abandoned.
    CHECK(false);
    return -1;
}

static void
__TestInitialDescriptor(void)
{
    usb_device_context_t device = { .device_mps = 64 };
    uint8_t output[8];
    enum USBTransferCode result;
    unsigned int i;

    CHECK(UsbInitialize() == OS_EOK);

    // A failed transfer must leave the caller's buffer untouched, even when the
    // host returned some bytes before the stall.
    g_usbStatus = OS_EOK;
    g_usbResult = CTT_USB_TRANSFER_STATUS_STALL;
    g_receivedBytes = 3;
    memset(output, 0xa5, sizeof(output));
    result = UsbExecutePacket(&device, USBPACKET_DIRECTION_IN, USBPACKET_TYPE_GET_DESC,
        0, USB_DESCRIPTOR_DEVICE, 0, 8, output);
    CHECK(result == USBTRANSFERCODE_STALL && g_replyReady);
    CHECK(g_tokens == 1 && g_revokes == 1);
    for (i = 0; i < sizeof(output); i++) {
        CHECK(output[i] == 0xa5);
    }

    // An OS error from the host is not a successful transfer either.
    g_usbStatus = OS_EUNKNOWN;
    g_receivedBytes = 8;
    result = UsbExecutePacket(&device, USBPACKET_DIRECTION_IN, USBPACKET_TYPE_GET_DESC,
        0, USB_DESCRIPTOR_DEVICE, 0, 8, output);
    CHECK(result != USBTRANSFERCODE_SUCCESS && g_tokens == 2 && g_revokes == 2);
    for (i = 0; i < sizeof(output); i++) {
        CHECK(output[i] == 0xa5);
    }

    // Success copies the descriptor from the data stage.
    g_usbStatus = OS_EOK;
    g_usbResult = CTT_USB_TRANSFER_STATUS_SUCCESS;
    result = UsbExecutePacket(&device, USBPACKET_DIRECTION_IN, USBPACKET_TYPE_GET_DESC,
        0, USB_DESCRIPTOR_DEVICE, 0, 8, output);
    CHECK(result == USBTRANSFERCODE_SUCCESS && g_tokens == 3 && g_revokes == 3);
    CHECK(memcmp(output, g_descriptorBytes, 8) == 0);
    UsbCleanup();
    puts("USB control request: token on the pool buffer, revoke, failure without copy and success copy passed");
}
