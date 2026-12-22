// The pipe calls of libusb (UsbPipeOpen, UsbPipeSubmit, UsbPipeFlush,
// UsbPipeClose) against a fake host controller driver. They must give the
// controller exactly the access the direction needs, take the token away
// again once the controller has answered, and pass every answer on.
static struct {
    struct ctt_usb_pipe Description;
    unsigned int        TokenScope;
    uint32_t            TokenOffset, TokenLength;
    int                 Opens, Submits, Flushes, Closes;
    oserr_t             Status;
    int                 FailSend;
    uuid_t              DeviceId;
    uint32_t            PipeId;
    struct ctt_usb_pipe_request Requests[USB_PIPE_REQUESTS_MAX];
    uint32_t            RequestCount;
} g_pipeHost;

int
ctt_usbhost_open_pipe(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    const uuid_t                   deviceId,
    const struct ctt_usb_pipe*     pipe)
{
    SHMTransfer_t pool;

    // The token of this request is live, and no other one is.
    CHECK(g_tokens == g_revokes + 1);
    CHECK(__FromSysSHMTransfer(&pipe->pool, &pool) == OS_EOK);
    g_pipeHost.Opens++;
    g_pipeHost.Description = *pipe;
    g_pipeHost.DeviceId = deviceId;
    g_pipeHost.TokenScope = pool.Token.Options.Scope;
    g_pipeHost.TokenOffset = pool.RelativeOffset;
    g_pipeHost.TokenLength = pool.RequestedLength;
    return g_pipeHost.FailSend ? -1 : 0;
}

int
ctt_usbhost_open_pipe_result(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    oserr_t*                       status_out,
    uint32_t*                      pipeId_out,
    uint32_t*                      slotLimit_out)
{
    // The token is still live while the answer is read.
    CHECK(g_tokens == g_revokes + 1);
    *status_out = g_pipeHost.Status;
    *pipeId_out = 31;
    *slotLimit_out = 63;
    return 0;
}

int
ctt_usbhost_submit_pipe(
    gracht_client_t*                   client,
    struct gracht_message_context*     context,
    const uuid_t                       deviceId,
    const uint32_t                     pipeId,
    const struct ctt_usb_pipe_request* requests,
    const uint32_t                     requests_count)
{
    CHECK(requests_count >= 1 && requests_count <= USB_PIPE_REQUESTS_MAX);
    g_pipeHost.Submits++;
    g_pipeHost.DeviceId = deviceId;
    g_pipeHost.PipeId = pipeId;
    g_pipeHost.RequestCount = requests_count;
    memcpy(g_pipeHost.Requests, requests, requests_count * sizeof(*requests));
    return g_pipeHost.FailSend ? -1 : 0;
}

int
ctt_usbhost_flush_pipe(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    const uuid_t                   deviceId,
    const uint32_t                 pipeId)
{
    g_pipeHost.Flushes++;
    g_pipeHost.DeviceId = deviceId;
    g_pipeHost.PipeId = pipeId;
    return g_pipeHost.FailSend ? -1 : 0;
}

int
ctt_usbhost_flush_pipe_result(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    oserr_t*                       status_out,
    uint32_t*                      round_out)
{
    *status_out = g_pipeHost.Status;
    *round_out = 9;
    return 0;
}

int
ctt_usbhost_close_pipe(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    const uuid_t                   deviceId,
    const uint32_t                 pipeId)
{
    g_pipeHost.Closes++;
    g_pipeHost.DeviceId = deviceId;
    g_pipeHost.PipeId = pipeId;
    return g_pipeHost.FailSend ? -1 : 0;
}

int
ctt_usbhost_close_pipe_result(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    oserr_t*                       status_out)
{
    *status_out = g_pipeHost.Status;
    return 0;
}

static void
__TestPipeClient(void)
{
    usb_device_context_t device = {
        .controller_device_id = 12, .controller_driver_id = 40, .hub_address = 2, .port_address = 4,
        .device_address = 6, .speed = USBSPEED_SUPER
    };
    UsbPipeDescription_t description = {
        .EndpointAddress = 0x81, .MaxPacketSize = 1024, .MaxBurst = 3, .PoolHandle = 7,
        .PoolOffset = 4096 + 2048, .SlotSize = 2048, .SlotCount = 128
    };
    struct ctt_usb_pipe_request requests[USB_PIPE_REQUESTS_MAX + 1] = { { .slot = 5, .offset = 64, .length = 1536 } };
    UsbPipe_t pipe;
    uint32_t  round = 77;

    memset(&g_pipeHost, 0, sizeof(g_pipeHost));
    g_tokens = g_revokes = 0;
    g_usbStatus = OS_EOK;

    // An IN endpoint: the controller may write the pool and nothing more.
    // The endpoint number travels without its direction bit, the direction
    // on its own, and the token is gone once the answer is in.
    g_pipeHost.Status = OS_EOK;
    CHECK(UsbPipeOpen(&device, &description, &pipe) == OS_EOK);
    CHECK(g_pipeHost.Opens == 1 && g_tokens == 1 && g_revokes == 1);
    CHECK(g_pipeHost.TokenScope == GrantTokenScopeWrite);
    CHECK(g_pipeHost.TokenOffset == 2048 && g_pipeHost.TokenLength == 128 * 2048);
    CHECK(g_pipeHost.DeviceId == 12);
    CHECK(g_pipeHost.Description.hub_address == 2 && g_pipeHost.Description.port_address == 4);
    CHECK(g_pipeHost.Description.device_address == 6 && g_pipeHost.Description.endpoint_address == 1);
    CHECK(g_pipeHost.Description.direction == CTT_USB_TRANSFER_DIRECTION_IN);
    CHECK(g_pipeHost.Description.speed == CTT_USB_SPEED_SUPER);
    CHECK(g_pipeHost.Description.max_packet_size == 1024 && g_pipeHost.Description.max_burst == 3);
    CHECK(g_pipeHost.Description.slot_size == 2048 && g_pipeHost.Description.slot_count == 128);
    CHECK(pipe.ID == 31 && pipe.SlotLimit == 63);
    CHECK(pipe.ControllerDeviceId == 12 && pipe.ControllerDriverId == 40);

    // An OUT endpoint: the controller may read the pool.
    description.EndpointAddress = 0x02;
    CHECK(UsbPipeOpen(&device, &description, &pipe) == OS_EOK);
    CHECK(g_pipeHost.TokenScope == GrantTokenScopeRead && g_tokens == 2 && g_revokes == 2);
    CHECK(g_pipeHost.Description.endpoint_address == 2);
    CHECK(g_pipeHost.Description.direction == CTT_USB_TRANSFER_DIRECTION_OUT);

    // A refusal by the controller, and a request that could not be sent:
    // the token is taken away all the same and no pipe comes back.
    g_pipeHost.Status = OS_ENOTSUPPORTED;
    CHECK(UsbPipeOpen(&device, &description, &pipe) == OS_ENOTSUPPORTED);
    CHECK(g_tokens == 3 && g_revokes == 3 && pipe.ID == 0 && pipe.SlotLimit == 0);
    g_pipeHost.Status = OS_EOK;
    g_pipeHost.FailSend = 1;
    CHECK(UsbPipeOpen(&device, &description, &pipe) != OS_EOK);
    CHECK(g_tokens == 4 && g_revokes == 4 && pipe.ID == 0);
    g_pipeHost.FailSend = 0;

    // No slots, no slot size, or a pool size that does not fit 32 bits: no
    // token and no request.
    description.SlotCount = 0;
    CHECK(UsbPipeOpen(&device, &description, &pipe) == OS_EINVALPARAMS);
    description.SlotCount = 128;
    description.SlotSize = 0;
    CHECK(UsbPipeOpen(&device, &description, &pipe) == OS_EINVALPARAMS);
    description.SlotSize = 0x10000;
    description.SlotCount = 0x10000;
    CHECK(UsbPipeOpen(&device, &description, &pipe) == OS_EINVALPARAMS);
    CHECK(g_tokens == 4 && g_pipeHost.Opens == 4);

    // Submit: 1 to 32 requests in one message, to the pipe's controller.
    pipe = (UsbPipe_t) { .ControllerDriverId = 40, .ControllerDeviceId = 12, .ID = 31, .SlotLimit = 63 };
    CHECK(UsbPipeSubmit(&pipe, requests, 1) == OS_EOK);
    CHECK(g_pipeHost.Submits == 1 && g_pipeHost.DeviceId == 12 && g_pipeHost.PipeId == 31);
    CHECK(g_pipeHost.RequestCount == 1 && g_pipeHost.Requests[0].slot == 5);
    CHECK(g_pipeHost.Requests[0].offset == 64 && g_pipeHost.Requests[0].length == 1536);
    CHECK(UsbPipeSubmit(&pipe, requests, USB_PIPE_REQUESTS_MAX) == OS_EOK);
    CHECK(g_pipeHost.RequestCount == USB_PIPE_REQUESTS_MAX);
    CHECK(UsbPipeSubmit(&pipe, requests, 0) == OS_EINVALPARAMS);
    CHECK(UsbPipeSubmit(&pipe, requests, USB_PIPE_REQUESTS_MAX + 1) == OS_EINVALPARAMS);
    CHECK(g_pipeHost.Submits == 2);
    g_pipeHost.FailSend = 1;
    CHECK(UsbPipeSubmit(&pipe, requests, 1) != OS_EOK);
    g_pipeHost.FailSend = 0;

    // Flush and close pass the answer of the controller on.
    g_pipeHost.Status = OS_EOK;
    CHECK(UsbPipeFlush(&pipe, &round) == OS_EOK && round == 9);
    CHECK(g_pipeHost.Flushes == 1 && g_pipeHost.PipeId == 31 && g_pipeHost.DeviceId == 12);
    g_pipeHost.Status = OS_EBUSY;
    CHECK(UsbPipeFlush(&pipe, &round) == OS_EBUSY);
    g_pipeHost.FailSend = 1;
    round = 77;
    CHECK(UsbPipeFlush(&pipe, &round) != OS_EOK && round == 0);
    g_pipeHost.FailSend = 0;
    g_pipeHost.Status = OS_EBUSY;
    CHECK(UsbPipeClose(&pipe) == OS_EBUSY && g_pipeHost.Closes == 1);
    g_pipeHost.Status = OS_EOK;
    CHECK(UsbPipeClose(&pipe) == OS_EOK && g_pipeHost.PipeId == 31);
    g_pipeHost.Status = OS_ENOENT;
    CHECK(UsbPipeClose(&pipe) == OS_ENOENT);
    g_pipeHost.FailSend = 1;
    CHECK(UsbPipeClose(&pipe) != OS_EOK);
    g_pipeHost.FailSend = 0;
    puts("USB pipe client: access by direction, token taken away after the answer, 1 to 32 requests, "
         "answers passed on");
}
