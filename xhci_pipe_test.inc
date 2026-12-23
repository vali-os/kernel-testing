// Pipes of the usbhost contract (modules/serial/usb/common/transfer/pipe.c),
// run with the real xHCI transfer, command and endpoint code and the real USB
// manager against the command ring model of xhci_command_test.inc.
//
// A pipe binds one bulk endpoint to a pool of slots. The tests check its
// rules (docs/usb-ethernet-design.md, P1 to P7) and count the calls a frame
// costs: one call to start and one to end the device access of its slot, no
// mapping, no attach, and one doorbell write per message.
#define PIPE_TEST_CLIENT  7
#define PIPE_TEST_DEVICE  77
#define PIPE_TEST_SLOTS   128
#define PIPE_TEST_SLOT    2048
#define PIPE_RESULTS_MAX  512

// The xHCI completion codes the tests send that the driver has no name for.
#define PIPE_TEST_STALL_ERROR 6

static struct {
    // The answers the pipe code sent, and how many of each.
    int      Opens, Flushes, Closes;
    oserr_t  OpenStatus, FlushStatus, CloseStatus;
    uint32_t PipeId, SlotLimit, FlushRound;

    // The results events, in order. FailEvents makes the next sends fail.
    int           Events, FailEvents;
    gracht_conn_t EventClient;
    uint32_t      EventPipe, EventRound, EventResults;
    struct ctt_usb_pipe_result Results[PIPE_RESULTS_MAX];
    uint32_t      ResultCount;

    // Clients the pipe code registered with the server for events.
    // FailRegistration makes the next registration fail.
    int      Registrations;
    bool     FailRegistration;

    // Calls of the fake kernel and writes of the endpoint doorbell.
    int      Attaches;
    int      Doorbells;
    uint32_t DoorbellTarget;
} g_pipeTest;

static XhciDevice_t*  g_pipeDevice;
static UsbScheduler_t g_pipeScheduler;
static Device_t       g_pipeControllerDevice;
static reg64_t        g_pipeDcbaa[MODEL_SLOT + 1];

int
ctt_usbhost_open_pipe_response(
    struct gracht_message* message,
    oserr_t                status,
    uint32_t               pipeId,
    uint32_t               slotLimit)
{
    CHECK(message->client == PIPE_TEST_CLIENT || message->client == PIPE_TEST_CLIENT + 1);
    g_pipeTest.Opens++;
    g_pipeTest.OpenStatus = status;
    g_pipeTest.PipeId = pipeId;
    g_pipeTest.SlotLimit = slotLimit;
    return 0;
}

int
ctt_usbhost_flush_pipe_response(
    struct gracht_message* message,
    oserr_t                status,
    uint32_t               round)
{
    (void)message;
    g_pipeTest.Flushes++;
    g_pipeTest.FlushStatus = status;
    g_pipeTest.FlushRound = round;
    return 0;
}

int
ctt_usbhost_close_pipe_response(
    struct gracht_message* message,
    oserr_t                status)
{
    (void)message;
    g_pipeTest.Closes++;
    g_pipeTest.CloseStatus = status;
    return 0;
}

int
ctt_usbhost_event_pipe_results_single(
    gracht_server_t*                  server,
    const gracht_conn_t               client,
    const uint32_t                    pipeId,
    const uint32_t                    round,
    const struct ctt_usb_pipe_result* results,
    const uint32_t                    results_count)
{
    CHECK(server == (gracht_server_t*)0x5E);
    CHECK(results_count >= 1 && results_count <= USB_PIPE_BATCH_MAX);
    if (g_pipeTest.FailEvents > 0) {
        g_pipeTest.FailEvents--;
        return -1;
    }
    CHECK(g_pipeTest.ResultCount + results_count <= PIPE_RESULTS_MAX);
    memcpy(&g_pipeTest.Results[g_pipeTest.ResultCount], results, results_count * sizeof(*results));
    g_pipeTest.ResultCount += results_count;
    g_pipeTest.Events++;
    g_pipeTest.EventClient = client;
    g_pipeTest.EventPipe = pipeId;
    g_pipeTest.EventRound = round;
    g_pipeTest.EventResults = results_count;
    return 0;
}

int
gracht_server_register_client(
    const struct gracht_message* message)
{
    CHECK(message->client == PIPE_TEST_CLIENT || message->client == PIPE_TEST_CLIENT + 1);
    if (g_pipeTest.FailRegistration) {
        g_pipeTest.FailRegistration = false;
        return -1;
    }
    g_pipeTest.Registrations++;
    return 0;
}

void
gracht_server_defer_message(
    struct gracht_message* in,
    struct gracht_message* out)
{
    memcpy(out, in, GRACHT_MESSAGE_DEFERRABLE_SIZE(in));
}

// The driver's view of the client's pool: the same handle the fake mapping
// call of the harness expects.
oserr_t
SHMAttachToken(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handleOut)
{
    CHECK(token->Options.ResourceType == GrantTokenResourceTypeSHM);
    g_pipeTest.Attaches++;
    *handleOut = (OSHandle_t) { .ID = 17, .Payload = g_source };
    return OS_EOK;
}

// Counts the writes of the endpoint doorbell of the model's slot. Every
// other write goes to the command ring model.
static bool
__PipeModelWrite(
    _In_ volatile void* destination,
    _In_ uint32_t       value)
{
    if (destination == &g_modelDoorbells[MODEL_SLOT]) {
        g_pipeTest.Doorbells++;
        g_pipeTest.DoorbellTarget = value;
        return true;
    }
    return __ModelWrite(destination, value);
}

// A running controller with one addressed device at USB address 5 that has
// no endpoint yet. The driver creates and configures an endpoint itself when
// the first slot of a pipe is queued.
static void
__PipeSetup(
    _In_ enum USBSpeed speed)
{
    XhciController_t* controller = &g_cancelController;

    __ModelSetup();
    memset(&g_pipeTest, 0, sizeof(g_pipeTest));
    memset(&g_pipeScheduler, 0, sizeof(g_pipeScheduler));
    memset(g_descriptors, 0, sizeof(g_descriptors));
    g_pipeControllerDevice.Id = PIPE_TEST_DEVICE;
    controller->Base.Device = &g_pipeControllerDevice;
    controller->Base.Scheduler = &g_pipeScheduler;
    atomic_store(&g_nextPipeId, 1);
    controller->DCBaa = g_pipeDcbaa;
    g_pipeScheduler.Settings.Pools[XHCI_TD_POOL].ElementPool = (uint8_t*)g_descriptors;
    g_pipeScheduler.Settings.Pools[XHCI_TD_POOL].ElementAlignedSize = sizeof(g_descriptors[0]);
    g_pipeScheduler.Settings.Pools[XHCI_TD_POOL].ElementObjectOffset = offsetof(XhciTransferDescriptor_t, Object);

    g_pipeDevice = calloc(1, sizeof(XhciDevice_t));
    CHECK(g_pipeDevice != NULL);
    g_pipeDevice->SlotId = MODEL_SLOT;
    g_pipeDevice->UsbAddress = 5;
    g_pipeDevice->Speed = (uint8_t)speed;
    g_pipeDevice->State = XHCI_DEVICE_ADDRESSED;
    g_pipeDevice->DeviceContext = g_modelDeviceContext;
    g_pipeDevice->InputContext = g_modelInputContext;
    ELEMENT_INIT(&g_pipeDevice->Header, 0, g_pipeDevice);
    list_append(&controller->Devices, &g_pipeDevice->Header);
    controller->Slots[MODEL_SLOT] = g_pipeDevice;

    g_volatileWriteModel = __PipeModelWrite;
    g_allowMappingOffset = true;
    g_mapCalls = g_unmapCalls = g_beginCalls = g_endCalls = g_shmReleases = 0;
    g_descriptorAllocations = g_descriptorFrees = 0;
    g_failUnmapAfter = -1;
}

// Sends an open_pipe request. The pool starts poolOffset bytes into its
// first page, and the token allows the given access.
static void
__PipeOpenFrom(
    _In_ gracht_conn_t                   client,
    _In_ uint8_t                         endpoint,
    _In_ enum ctt_usb_transfer_direction direction,
    _In_ enum USBSpeed                   speed,
    _In_ uint32_t                        slotSize,
    _In_ uint32_t                        slotCount,
    _In_ uint32_t                        poolOffset,
    _In_ unsigned int                    scope)
{
    struct gracht_message message = { .client = client };
    struct ctt_usb_pipe   description = {
        .device_address = 5, .endpoint_address = endpoint, .direction = direction,
        .speed = (enum ctt_usb_speed)speed, .max_packet_size = speed >= USBSPEED_SUPER ? 1024 : 512,
        .max_burst = 3, .slot_size = slotSize, .slot_count = slotCount
    };
    SHMTransfer_t         pool = {
        .Token = {
            .ControlHandleID = 9, .Version = GRANT_TOKEN_VERSION, .ExportGlobalHandleID = 9,
            .Options = {
                .ResourceType = GrantTokenResourceTypeSHM, .TargetType = GrantTokenTargetTypeAny,
                .TargetGlobalHandleID = UUID_INVALID, .Scope = scope,
                .Data.SHM = { .Offset = 0, .Length = 4096 + PIPE_TEST_SLOTS * PIPE_TEST_SLOT }
            }
        },
        .RangeMode = SHMTransferRangeSubrange,
        .RelativeOffset = poolOffset,
        .RequestedLength = PIPE_TEST_SLOTS * PIPE_TEST_SLOT
    };

    CHECK(__ToSysSHMTransfer(&pool, &description.pool) == OS_EOK);
    ctt_usbhost_open_pipe_invocation(&message, PIPE_TEST_DEVICE, &description);
}

// Opens the usual pipe of the tests on endpoint 1: 128 slots of 2048 bytes.
static uint32_t
__PipeOpen(
    _In_ enum ctt_usb_transfer_direction direction,
    _In_ enum USBSpeed                   speed)
{
    int opens = g_pipeTest.Opens;

    __PipeOpenFrom(PIPE_TEST_CLIENT, 1, direction, speed, PIPE_TEST_SLOT, PIPE_TEST_SLOTS, 0,
        direction == CTT_USB_TRANSFER_DIRECTION_IN ? GrantTokenScopeWrite : GrantTokenScopeRead);
    CHECK(g_pipeTest.Opens == opens + 1 && g_pipeTest.OpenStatus == OS_EOK);
    return g_pipeTest.PipeId;
}

static void
__PipeSubmit(
    _In_ uint32_t                           pipeId,
    _In_ const struct ctt_usb_pipe_request* requests,
    _In_ uint32_t                           count)
{
    struct gracht_message message = { .client = PIPE_TEST_CLIENT };

    ctt_usbhost_submit_pipe_invocation(&message, PIPE_TEST_DEVICE, pipeId, requests, count);
}

static void
__PipeFlush(
    _In_ uint32_t pipeId)
{
    struct gracht_message message = { .client = PIPE_TEST_CLIENT };

    ctt_usbhost_flush_pipe_invocation(&message, PIPE_TEST_DEVICE, pipeId);
}

static void
__PipeClose(
    _In_ uint32_t pipeId)
{
    struct gracht_message message = { .client = PIPE_TEST_CLIENT };

    ctt_usbhost_close_pipe_invocation(&message, PIPE_TEST_DEVICE, pipeId);
}

static UsbManagerPipe_t*
__PipeGet(
    _In_ uint32_t pipeId)
{
    UsbManagerPipe_t* pipe = __FindPipe(&g_cancelController.Base, pipeId, PIPE_TEST_CLIENT);

    CHECK(pipe != NULL);
    return pipe;
}

// The model controller ends the transfer of a slot: a transfer event for its
// TRB with the given completion code and the bytes it did not move.
static bool
__PipeTransferEvent(
    _In_ uint32_t pipeId,
    _In_ uint32_t slot,
    _In_ uint32_t code,
    _In_ uint32_t residual)
{
    UsbManagerTransfer_t*     transfer = __PipeGet(pipeId)->Slots[slot].Transfer;
    XhciTransferDescriptor_t* descriptor = transfer->RootElement;
    XhciTrb_t                 event;

    CHECK(descriptor != NULL && descriptor->Endpoint != NULL);
    event = (XhciTrb_t) {
        .Parameter = descriptor->Endpoint->TransferRing.DeviceBase +
            descriptor->FirstTrbIndex * sizeof(XhciTrb_t),
        .Status = (code << 24) | residual,
        .Control = XHCI_TRB_CONTROL_SLOT_ID(MODEL_SLOT) |
            XHCI_TRB_CONTROL_EP_ID(descriptor->Endpoint->DeviceContextIndex)
    };
    return XhciTransferHandleEvent(&g_cancelController, &event);
}

// One pass of the manager over the finished transfers, as after an interrupt.
static void
__PipeProcess(void)
{
    UsbManagerProcessTransfers(&g_cancelController.Base);
}

// Closes the pipe and checks that nothing of it is left: every mapping is
// gone, the pool is released once and no descriptor is in use.
static void
__PipeTeardown(
    _In_ uint32_t pipeId)
{
    int closes = g_pipeTest.Closes;
    int i;

    __PipeClose(pipeId);
    CHECK(g_pipeTest.Closes == closes + 1 && g_pipeTest.CloseStatus == OS_EOK);
    CHECK(g_mapCalls == PIPE_TEST_SLOTS && g_unmapCalls == PIPE_TEST_SLOTS && g_shmReleases == 1);
    CHECK(g_beginCalls == g_endCalls);
    CHECK(g_cancelController.Base.Pipes.head == NULL);
    CHECK(g_cancelController.Base.TransactionList.head == NULL);
    for (i = 0; i < 16; i++) {
        CHECK(!(g_descriptors[i].Object.Flags & USB_ELEMENT_ALLOCATED));
    }
}

// Frees the endpoints the driver created and the device of the fixture.
static void
__PipeFixtureTeardown(void)
{
    XhciController_t* controller = &g_cancelController;

    if (g_pipeDevice != NULL) {
        CHECK(XhciEndpointDestroyDevice(controller, g_pipeDevice) == OS_EOK);
        list_remove(&controller->Devices, &g_pipeDevice->Header);
        free(g_pipeDevice);
        g_pipeDevice = NULL;
    }
    g_allowMappingOffset = false;
    __ModelTeardown();
}

// Opening a pipe: what is refused, and what a good open costs.
static void
__TestPipeOpen(void)
{
    static const struct {
        uint8_t      Endpoint;
        uint32_t     SlotSize;
        uint32_t     SlotCount;
        uint32_t     PoolOffset;
        unsigned int Scope;
        oserr_t      Expected;
    } refused[] = {
        { 1, 0, 128, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },             // No slot size.
        { 1, 8192, 16, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },           // A slot larger than a page.
        { 1, 1536, 128, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },          // Slots would cross pages.
        { 1, 2048, 128, 512, GrantTokenScopeWrite, OS_EINVALPARAMS },        // The first slot crosses a page.
        { 1, 2048, 0, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },            // No slots.
        { 1, 64, USB_PIPE_SLOTS_MAX + 1, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },      // More slots than a pipe may have.
        { 1, 2048, 129, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },          // More slots than the pool has.
        { 0, 2048, 128, 0, GrantTokenScopeWrite, OS_EINVALPARAMS },          // The control endpoint.
        { 1, 2048, 128, 0, GrantTokenScopeRead, OS_EPERMISSIONS },           // IN needs write access.
    };
    int     maps;
    size_t  i;

    __PipeSetup(USBSPEED_HIGH);
    maps = g_maps;
    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        __PipeOpenFrom(PIPE_TEST_CLIENT, refused[i].Endpoint, CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH,
            refused[i].SlotSize, refused[i].SlotCount, refused[i].PoolOffset, refused[i].Scope);
        CHECK(g_pipeTest.Opens == (int)i + 1 && g_pipeTest.OpenStatus == refused[i].Expected);
        CHECK(g_pipeTest.Attaches == 0 && g_mapCalls == 0);
        CHECK(g_cancelController.Base.Pipes.head == NULL);
    }
    // A speed the contract does not have.
    __PipeOpenFrom(PIPE_TEST_CLIENT, 1, CTT_USB_TRANSFER_DIRECTION_IN, (enum USBSpeed)(USBSPEED_SUPER_PLUS + 1),
        2048, 128, 0, GrantTokenScopeWrite);
    CHECK(g_pipeTest.OpenStatus == OS_EINVALPARAMS && g_mapCalls == 0);
    // An OUT pipe needs read access, and write access alone does not give it.
    __PipeOpenFrom(PIPE_TEST_CLIENT, 1, CTT_USB_TRANSFER_DIRECTION_OUT, USBSPEED_HIGH,
        2048, 128, 0, GrantTokenScopeWrite);
    CHECK(g_pipeTest.OpenStatus == OS_EPERMISSIONS && g_mapCalls == 0);

    // The results go to the client as events, so it must be registered with
    // the server. Without that the pipe is not opened.
    g_pipeTest.Opens = 0;
    g_pipeTest.Registrations = 0;
    g_pipeTest.FailRegistration = true;
    __PipeOpenFrom(PIPE_TEST_CLIENT, 1, CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH,
        PIPE_TEST_SLOT, PIPE_TEST_SLOTS, 0, GrantTokenScopeWrite);
    CHECK(g_pipeTest.Opens == 1 && g_pipeTest.OpenStatus == OS_EUNKNOWN);
    CHECK(g_pipeTest.Attaches == 0 && g_mapCalls == 0 && g_cancelController.Base.Pipes.head == NULL);

    // A good open: one attach, one mapping per slot and nothing else. The
    // answer names the pipe and the 63 transfers an endpoint ring holds.
    g_pipeTest.Opens = 0;
    CHECK(__PipeOpen(CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH) == 1);
    CHECK(g_pipeTest.Registrations == 1);
    CHECK(g_pipeTest.SlotLimit == XHCI_RING_TRB_COUNT - 1);
    CHECK(g_pipeTest.Attaches == 1 && g_mapCalls == PIPE_TEST_SLOTS && g_maps == maps + PIPE_TEST_SLOTS);
    CHECK(g_beginCalls == 0 && g_descriptorAllocations == 0 && g_pipeTest.Doorbells == 0);
    CHECK(g_cancelController.Base.TransactionList.count == PIPE_TEST_SLOTS);

    // The endpoint has its pipe. The other direction of it is free, and so
    // is the endpoint for nobody else's pipe ID.
    __PipeOpenFrom(PIPE_TEST_CLIENT, 1, CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH,
        2048, 128, 0, GrantTokenScopeWrite);
    CHECK(g_pipeTest.OpenStatus == OS_EEXISTS && g_mapCalls == PIPE_TEST_SLOTS);

    // Another client cannot flush, close or use the pipe.
    {
        struct gracht_message      other = { .client = PIPE_TEST_CLIENT + 1 };
        struct ctt_usb_pipe_request request = { .slot = 0, .offset = 0, .length = 64 };

        ctt_usbhost_flush_pipe_invocation(&other, PIPE_TEST_DEVICE, 1);
        CHECK(g_pipeTest.Flushes == 1 && g_pipeTest.FlushStatus == OS_ENOENT);
        ctt_usbhost_close_pipe_invocation(&other, PIPE_TEST_DEVICE, 1);
        CHECK(g_pipeTest.Closes == 1 && g_pipeTest.CloseStatus == OS_ENOENT);
        ctt_usbhost_submit_pipe_invocation(&other, PIPE_TEST_DEVICE, 1, &request, 1);
        CHECK(g_beginCalls == 0 && g_pipeTest.Events == 0);
        CHECK(__PipeGet(1)->Slots[0].State == USB_PIPE_SLOT_IDLE);
        g_pipeTest.Closes = 0;
    }

    __PipeTeardown(1);
    CHECK(g_unmapCalls == PIPE_TEST_SLOTS);
    // A pipe that is gone answers OS_ENOENT, which tells a client that
    // nothing of its pool is mapped any more.
    __PipeFlush(1);
    CHECK(g_pipeTest.FlushStatus == OS_ENOENT);
    __PipeClose(1);
    CHECK(g_pipeTest.CloseStatus == OS_ENOENT);

    // An event names its pipe by the ID alone, so an ID is never used a
    // second time, also not on the same endpoint.
    CHECK(__PipeOpen(CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH) == 2);
    __PipeClose(2);
    CHECK(g_pipeTest.CloseStatus == OS_EOK && g_cancelController.Base.Pipes.head == NULL);
    __PipeFixtureTeardown();
    puts("USB pipes: open checks the pool and the slots, maps each slot once, one pipe per endpoint, "
         "one client per pipe passed");
}

// Many frames through an IN pipe on a SuperSpeed endpoint: what each one
// costs, where the controller is told to write, and what the results say.
static void
__TestPipeFrames(void)
{
    struct ctt_usb_pipe_request requests[8];
    const reg32_t*              inputControl = (const reg32_t*)g_modelInputContext;
    const reg32_t*              inputEndpoint = (const reg32_t*)&g_modelInputContext[(3 + 1) * MODEL_CONTEXT];
    XhciEndpoint_t*             endpoint;
    uint32_t                    pipeId;
    uint32_t                    frame = 0;
    uint32_t                    i;
    int                         batch;

    __PipeSetup(USBSPEED_SUPER);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_SUPER);

    // The first batch finds no endpoint. The driver creates it and sends
    // Configure Endpoint, and the slots wait for that command.
    for (i = 0; i < 8; i++) {
        requests[i] = (struct ctt_usb_pipe_request) { .slot = i, .offset = 64, .length = 1536 };
    }
    __PipeSubmit(pipeId, requests, 8);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_CONFIGURE_ENDPOINT] == 1);
    CHECK(g_beginCalls == 0 && g_pipeTest.Doorbells == 0 && __PipeGet(pipeId)->QueuedCount == 8);

    // The endpoint context of bulk IN 1: context index 3, type 6 (bulk IN),
    // 1024-byte packets and the burst size 3 of the companion descriptor.
    CHECK(inputControl[1] & (1U << 3));
    CHECK(((inputEndpoint[1] >> 3) & 7) == 6 && (inputEndpoint[1] >> 16) == 1024);
    CHECK(((inputEndpoint[1] >> 8) & 0xFF) == 3);

    // The command completes and the eight slots go to the ring: eight calls
    // to start their device access, one descriptor each, one TRB each.
    __ModelDeliver();
    endpoint = g_pipeDevice->Endpoints[3];
    CHECK(endpoint != NULL && endpoint->State == XHCI_ENDPOINT_RUNNING);
    CHECK(g_beginCalls == 8 && g_endCalls == 0 && endpoint->TransferRing.Used == 8);
    CHECK(g_descriptorAllocations == 8 && g_pipeTest.Doorbells >= 1);
    CHECK(g_pipeTest.DoorbellTarget == 3);
    for (i = 0; i < 8; i++) {
        // Slot i lies at byte i * 2048 of the pool, and the controller is
        // told to write 1536 bytes from byte 64 of the slot.
        CHECK(endpoint->TransferRing.Trbs[i].Parameter == 0x100000000ULL + i * PIPE_TEST_SLOT + 64);
        CHECK((endpoint->TransferRing.Trbs[i].Status & 0x1FFFF) == 1536);
    }
    CHECK(g_lastBeginOffset == 64 && g_lastBeginLength == 1536);

    // The eight frames arrive, each shorter than the slot by a different
    // amount, and are handled in one pass: one event with eight results.
    for (i = 0; i < 8; i++) {
        CHECK(__PipeTransferEvent(pipeId, i, XHCI_TRB_COMPLETION_SHORT_PACKET, 1536 - (60 + i)));
    }
    CHECK(g_pipeTest.Events == 0);
    __PipeProcess();
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.EventResults == 8 && g_pipeTest.ResultCount == 8);
    CHECK(g_pipeTest.EventClient == PIPE_TEST_CLIENT && g_pipeTest.EventPipe == pipeId);
    CHECK(g_pipeTest.EventRound == 0);
    for (i = 0; i < 8; i++) {
        CHECK(g_pipeTest.Results[i].slot == i && g_pipeTest.Results[i].status == OS_EOK);
        CHECK(g_pipeTest.Results[i].result == CTT_USB_TRANSFER_STATUS_SUCCESS);
        CHECK(g_pipeTest.Results[i].length == 60 + i);
    }
    CHECK(g_endCalls == 8 && g_descriptorFrees == 8 && endpoint->TransferRing.Used == 0);
    CHECK(__PipeGet(pipeId)->QueuedCount == 0);

    // 1000 more frames in batches of 8, over all 128 slots. Each batch costs
    // one doorbell write, each frame one call to start and one to end its
    // device access. Nothing is mapped, attached or unmapped.
    g_pipeTest.Doorbells = 0;
    g_beginCalls = g_endCalls = 0;
    g_pipeTest.Events = 0;
    g_pipeTest.ResultCount = 0;
    for (batch = 0; batch < 125; batch++) {
        for (i = 0; i < 8; i++, frame++) {
            requests[i] = (struct ctt_usb_pipe_request) {
                .slot = frame % PIPE_TEST_SLOTS, .offset = 0, .length = 1536
            };
        }
        __PipeSubmit(pipeId, requests, 8);
        CHECK(g_pipeTest.Doorbells == batch + 1);
        for (i = 0; i < 8; i++) {
            CHECK(__PipeTransferEvent(pipeId, requests[i].slot, XHCI_TRB_COMPLETION_SUCCESS, 0));
        }
        __PipeProcess();
        CHECK(g_pipeTest.Events == batch + 1 && g_pipeTest.EventResults == 8);
        g_pipeTest.ResultCount = 0;
    }
    CHECK(frame == 1000 && g_beginCalls == 1000 && g_endCalls == 1000);
    // After a batch every transfer writes its doorbell at once again.
    CHECK(g_cancelController.DoorbellMode == XHCI_DOORBELL_WRITE_AT_ONCE);
    CHECK(g_mapCalls == PIPE_TEST_SLOTS && g_unmapCalls == 0 && g_pipeTest.Attaches == 1);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_CONFIGURE_ENDPOINT] == 1);
    CHECK(g_descriptorAllocations == g_descriptorFrees);
    CHECK(g_testWarningLines == 0 && g_testErrorLines == 0);

    // A batch that reaches two endpoints owes two writes. The first one is
    // made when the second endpoint comes, the second one at the end.
    g_pipeTest.Doorbells = 0;
    HCITransferBatchBegin(&g_cancelController.Base);
    __RingDoorbell(&g_cancelController, MODEL_SLOT, 2);
    __RingDoorbell(&g_cancelController, MODEL_SLOT, 2);
    CHECK(g_pipeTest.Doorbells == 0);
    __RingDoorbell(&g_cancelController, MODEL_SLOT, 3);
    CHECK(g_pipeTest.Doorbells == 1 && g_pipeTest.DoorbellTarget == 2);
    HCITransferBatchEnd(&g_cancelController.Base);
    CHECK(g_pipeTest.Doorbells == 2 && g_pipeTest.DoorbellTarget == 3);
    // A batch without a transfer writes nothing.
    HCITransferBatchBegin(&g_cancelController.Base);
    HCITransferBatchEnd(&g_cancelController.Base);
    CHECK(g_pipeTest.Doorbells == 2);

    __PipeTeardown(pipeId);
    __PipeFixtureTeardown();
    puts("USB pipes: 1000 frames cost 1000 begin and 1000 end calls, 125 doorbell writes and 125 events, "
         "no mapping, the burst size reaches the endpoint context passed");
}

// Requests the pipe cannot take, and a results event that cannot be sent.
static void
__TestPipeRefusals(void)
{
    struct ctt_usb_pipe_request requests[USB_PIPE_BATCH_MAX + 1];
    uint32_t                    pipeId;
    uint32_t                    i;

    __PipeSetup(USBSPEED_HIGH);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_OUT, USBSPEED_HIGH);

    // Slot 0 goes to the controller (after Configure Endpoint).
    requests[0] = (struct ctt_usb_pipe_request) { .slot = 0, .offset = 0, .length = 60 };
    __PipeSubmit(pipeId, requests, 1);
    __ModelDeliver();
    CHECK(g_beginCalls == 1 && g_pipeTest.Events == 0);

    // One message with every kind of bad request. The ones that name an idle
    // slot get a result at once, in one event. The one for the queued slot 0
    // and the one for slot 128 are dropped with one warning each.
    requests[0] = (struct ctt_usb_pipe_request) { .slot = 0, .offset = 0, .length = 60 };
    requests[1] = (struct ctt_usb_pipe_request) { .slot = PIPE_TEST_SLOTS, .offset = 0, .length = 60 };
    requests[2] = (struct ctt_usb_pipe_request) { .slot = 1, .offset = 0, .length = 0 };
    requests[3] = (struct ctt_usb_pipe_request) { .slot = 2, .offset = 2000, .length = 49 };
    requests[4] = (struct ctt_usb_pipe_request) { .slot = 3, .offset = 2049, .length = 1 };
    requests[5] = (struct ctt_usb_pipe_request) { .slot = 4, .offset = 0xFFFFFFF0, .length = 0x20 };
    __PipeSubmit(pipeId, requests, 6);
    CHECK(g_beginCalls == 1 && g_testWarningLines == 2);
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.EventResults == 4);
    for (i = 0; i < 4; i++) {
        CHECK(g_pipeTest.Results[i].slot == i + 1 && g_pipeTest.Results[i].status == OS_EINVALPARAMS);
        CHECK(g_pipeTest.Results[i].length == 0);
        CHECK(__PipeGet(pipeId)->Slots[i + 1].State == USB_PIPE_SLOT_IDLE);
    }

    // The same two mistakes again print nothing more.
    __PipeSubmit(pipeId, requests, 2);
    CHECK(g_testWarningLines == 2 && g_pipeTest.Events == 1 && g_beginCalls == 1);

    // A slot may use its last byte, and the whole slot.
    requests[0] = (struct ctt_usb_pipe_request) { .slot = 5, .offset = 2047, .length = 1 };
    requests[1] = (struct ctt_usb_pipe_request) { .slot = 6, .offset = 0, .length = 2048 };
    __PipeSubmit(pipeId, requests, 2);
    CHECK(g_beginCalls == 3 && g_pipeTest.Events == 1);

    // A message carries 32 requests. The 33rd is refused. The descriptor
    // pool of the test has 16 entries, so the slots behind the first 16 are
    // refused by the controller driver, each with a result of its own.
    g_pipeTest.ResultCount = 0;
    for (i = 0; i <= USB_PIPE_BATCH_MAX; i++) {
        requests[i] = (struct ctt_usb_pipe_request) { .slot = 10 + i, .offset = 0, .length = 64 };
    }
    __PipeSubmit(pipeId, requests, USB_PIPE_BATCH_MAX + 1);
    CHECK(g_beginCalls == 16);
    CHECK(g_pipeTest.ResultCount == USB_PIPE_BATCH_MAX + 1 - 13);
    CHECK(g_pipeTest.Results[g_pipeTest.ResultCount - 1].slot == 10 + USB_PIPE_BATCH_MAX);
    CHECK(g_pipeTest.Results[g_pipeTest.ResultCount - 1].status == OS_EINVALPARAMS);
    CHECK(g_pipeTest.Results[0].slot == 23 && g_pipeTest.Results[0].status != OS_EOK);
    CHECK(__PipeGet(pipeId)->QueuedCount == 16);

    // Two transfers end while the client cannot be reached: the results are
    // kept, with one warning, and leave with the next pass in their order.
    g_pipeTest.ResultCount = 0;
    g_pipeTest.Events = 0;
    g_pipeTest.FailEvents = 2;
    CHECK(__PipeTransferEvent(pipeId, 6, XHCI_TRB_COMPLETION_SUCCESS, 0));
    CHECK(__PipeTransferEvent(pipeId, 5, XHCI_TRB_COMPLETION_SUCCESS, 0));
    __PipeProcess();
    CHECK(g_pipeTest.Events == 0 && g_testWarningLines == 3);
    CHECK(__PipeGet(pipeId)->Slots[6].State == USB_PIPE_SLOT_DONE);
    // A slot whose result has not left is not free for a new request.
    requests[0] = (struct ctt_usb_pipe_request) { .slot = 6, .offset = 0, .length = 64 };
    __PipeSubmit(pipeId, requests, 1);
    CHECK(g_pipeTest.Events == 0 && g_beginCalls == 16);
    CHECK(__PipeTransferEvent(pipeId, 0, XHCI_TRB_COMPLETION_SUCCESS, 0));
    __PipeProcess();
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.EventResults == 3 && g_testWarningLines == 3);
    CHECK(g_pipeTest.Results[0].slot == 6 && g_pipeTest.Results[1].slot == 5 && g_pipeTest.Results[2].slot == 0);
    CHECK(g_pipeTest.Results[0].length == 2048 && g_pipeTest.Results[1].length == 1);
    CHECK(g_pipeTest.Results[2].length == 60);

    // 64 results wait while the client cannot be reached. They leave in two
    // events of 32, the most one event carries.
    g_pipeTest.ResultCount = 0;
    g_pipeTest.Events = 0;
    for (i = 0; i < USB_PIPE_BATCH_MAX; i++) {
        requests[i] = (struct ctt_usb_pipe_request) { .slot = 40 + i, .offset = 0, .length = 0 };
    }
    g_pipeTest.FailEvents = 1;
    __PipeSubmit(pipeId, requests, USB_PIPE_BATCH_MAX);
    for (i = 0; i < USB_PIPE_BATCH_MAX; i++) {
        requests[i].slot = 40 + USB_PIPE_BATCH_MAX + i;
    }
    g_pipeTest.FailEvents = 1;
    __PipeSubmit(pipeId, requests, USB_PIPE_BATCH_MAX);
    CHECK(g_pipeTest.Events == 0 && __PipeGet(pipeId)->DoneCount == 2 * USB_PIPE_BATCH_MAX);
    __PipeProcess();
    CHECK(g_pipeTest.Events == 2 && g_pipeTest.EventResults == USB_PIPE_BATCH_MAX);
    CHECK(g_pipeTest.ResultCount == 2 * USB_PIPE_BATCH_MAX && g_pipeTest.Results[0].slot == 40);
    CHECK(g_pipeTest.Results[2 * USB_PIPE_BATCH_MAX - 1].slot == 40 + 2 * USB_PIPE_BATCH_MAX - 1);

    // A close while slots are queued is refused. Nothing is unmapped and the
    // pipe stays open.
    __PipeClose(pipeId);
    CHECK(g_pipeTest.CloseStatus == OS_EBUSY && g_unmapCalls == 0 && g_shmReleases == 0);
    CHECK(__PipeGet(pipeId)->State == USB_PIPE_OPEN);

    __PipeFlush(pipeId);
    __ModelDeliver();
    __ModelDeliver();
    CHECK(g_pipeTest.Flushes == 1 && g_pipeTest.FlushStatus == OS_EOK);
    __PipeTeardown(pipeId);
    __PipeFixtureTeardown();
    puts("USB pipes: bad requests get one error result or one warning, 32 requests per message, "
         "unsent results are kept in order, close waits for the slots passed");
}

// A flush takes every slot back: from a running endpoint with Stop Endpoint,
// from a halted one with Reset Endpoint. The round number tells old results
// from new ones.
static void
__TestPipeFlush(void)
{
    struct ctt_usb_pipe_request requests[8];
    XhciEndpoint_t*             endpoint;
    UsbManagerPipe_t*                  pipe;
    uint32_t                    pipeId;
    uint32_t                    i;

    __PipeSetup(USBSPEED_HIGH);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH);
    pipe = __PipeGet(pipeId);

    // A flush of an empty pipe answers at once and still starts a new round.
    __PipeFlush(pipeId);
    CHECK(g_pipeTest.Flushes == 1 && g_pipeTest.FlushStatus == OS_EOK && g_pipeTest.FlushRound == 1);

    for (i = 0; i < 8; i++) {
        requests[i] = (struct ctt_usb_pipe_request) { .slot = i, .offset = 0, .length = 1536 };
    }
    __PipeSubmit(pipeId, requests, 8);
    __ModelDeliver();
    endpoint = g_pipeDevice->Endpoints[3];
    CHECK(g_beginCalls == 8 && endpoint->TransferRing.Used == 8);
    // Below SuperSpeed a bulk endpoint has no bursts, whatever the client
    // passed on.
    CHECK(((((const reg32_t*)&g_modelInputContext[(3 + 1) * MODEL_CONTEXT])[1] >> 8) & 0xFF) == 0);

    // Slot 0 and 1 end, but their results cannot be sent. Then the client
    // flushes. The six slots on the ring need Stop Endpoint first.
    g_pipeTest.FailEvents = 100;
    CHECK(__PipeTransferEvent(pipeId, 0, XHCI_TRB_COMPLETION_SHORT_PACKET, 1000));
    CHECK(__PipeTransferEvent(pipeId, 1, XHCI_TRB_COMPLETION_SHORT_PACKET, 1000));
    __PipeProcess();
    CHECK(pipe->DoneCount == 2 && pipe->QueuedCount == 6 && g_pipeTest.Events == 0);
    __PipeFlush(pipeId);
    CHECK(g_pipeTest.Flushes == 1 && pipe->State == USB_PIPE_FLUSHING);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_STOP_ENDPOINT] == 1 && endpoint->State == XHCI_ENDPOINT_STOP_PENDING);

    // While it waits: a second flush and a close are refused, and a request
    // gets a result that says so.
    __PipeFlush(pipeId);
    CHECK(g_pipeTest.Flushes == 2 && g_pipeTest.FlushStatus == OS_EBUSY);
    __PipeClose(pipeId);
    CHECK(g_pipeTest.CloseStatus == OS_EBUSY);
    g_pipeTest.Flushes = 1;
    requests[0].slot = 20;
    __PipeSubmit(pipeId, requests, 1);
    CHECK(g_beginCalls == 8 && pipe->DoneCount == 3);
    CHECK(pipe->Slots[20].State == USB_PIPE_SLOT_DONE && pipe->Slots[20].Status == OS_EBUSY);
    requests[0].slot = 0;
    g_pipeTest.FailEvents = 0;

    // The controller reports the transfer it was working on as stopped. That
    // is no end of the transfer and no halt of the endpoint.
    CHECK(!__PipeTransferEvent(pipeId, 2, XHCI_TRB_COMPLETION_STOPPED, 1536));
    CHECK(!__PipeTransferEvent(pipeId, 2, XHCI_TRB_COMPLETION_STOPPED_LENGTH_INVALID, 0));
    CHECK(!__PipeTransferEvent(pipeId, 2, XHCI_TRB_COMPLETION_STOPPED_SHORT_PACKET, 100));
    CHECK(endpoint->State == XHCI_ENDPOINT_STOP_PENDING && pipe->Slots[2].State == USB_PIPE_SLOT_QUEUED);
    CHECK(pipe->Slots[2].Transfer->Dma.HardwareActive);

    // Slot 3 ends just before the controller stops. It gets no result either.
    CHECK(__PipeTransferEvent(pipeId, 3, XHCI_TRB_COMPLETION_SUCCESS, 0));

    // Stop Endpoint and Set TR Dequeue Pointer complete. Every slot is back,
    // the device access of each has ended, the three results that waited are
    // dropped, and the flush answers with round 2.
    __ModelDeliver();
    __ModelDeliver();
    CHECK(g_model.Executed[XHCI_TRB_TYPE_SET_TR_DEQUEUE] == 1 && g_model.ContextStateErrors == 0);
    CHECK(g_pipeTest.Flushes == 2 && g_pipeTest.FlushStatus == OS_EOK && g_pipeTest.FlushRound == 2);
    CHECK(pipe->State == USB_PIPE_OPEN && pipe->QueuedCount == 0 && pipe->DoneCount == 0);
    CHECK(g_beginCalls == 8 && g_endCalls == 8 && g_pipeTest.Events == 0);
    CHECK(endpoint->State == XHCI_ENDPOINT_RUNNING && endpoint->TransferRing.Used == 0);
    CHECK(endpoint->Pending.head == NULL);
    for (i = 0; i < 8; i++) {
        CHECK(pipe->Slots[i].State == USB_PIPE_SLOT_IDLE);
        CHECK(!pipe->Slots[i].Transfer->Dma.DeviceOwned && !pipe->Slots[i].Transfer->Dma.HardwareActive);
    }
    CHECK(pipe->Slots[20].State == USB_PIPE_SLOT_IDLE);
    CHECK(g_descriptorAllocations == g_descriptorFrees);

    // The slots work again after the flush, and their results carry round 2.
    g_model.Endpoints[3].State = XHCI_EP_CONTEXT_STATE_RUNNING;
    __ModelPublish();
    __PipeSubmit(pipeId, requests, 4);
    CHECK(g_beginCalls == 12 && endpoint->TransferRing.Used == 4);
    CHECK(__PipeTransferEvent(pipeId, 0, XHCI_TRB_COMPLETION_SUCCESS, 0));
    __PipeProcess();
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.EventRound == 2 && g_pipeTest.Results[0].slot == 0);

    // Slot 1 stalls. The endpoint halts, slot 1 gets its result, and the two
    // slots behind it stay with the controller.
    g_model.Endpoints[3].State = XHCI_EP_CONTEXT_STATE_HALTED;
    __ModelPublish();
    CHECK(__PipeTransferEvent(pipeId, 1, PIPE_TEST_STALL_ERROR, 1536));
    __PipeProcess();
    CHECK(g_pipeTest.Events == 2 && g_pipeTest.Results[1].slot == 1);
    CHECK(g_pipeTest.Results[1].status == OS_EOK);
    CHECK(g_pipeTest.Results[1].result == CTT_USB_TRANSFER_STATUS_STALL);
    CHECK(endpoint->State == XHCI_ENDPOINT_HALTED && pipe->QueuedCount == 2);

    // The flush of a halted endpoint uses Reset Endpoint, as Stop Endpoint
    // would be refused, and one command serves both slots.
    __PipeFlush(pipeId);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_RESET_ENDPOINT] == 1);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_STOP_ENDPOINT] == 1);
    __ModelDeliver();
    __ModelDeliver();
    CHECK(g_model.Executed[XHCI_TRB_TYPE_RESET_ENDPOINT] == 1 && g_model.ContextStateErrors == 0);
    CHECK(g_pipeTest.Flushes == 3 && g_pipeTest.FlushStatus == OS_EOK && g_pipeTest.FlushRound == 3);
    CHECK(pipe->QueuedCount == 0 && endpoint->State == XHCI_ENDPOINT_RUNNING);
    CHECK(g_beginCalls == g_endCalls && g_pipeTest.Events == 2);
    CHECK(g_testErrorLines == 0);

    // Both slots of a flush end by themselves before the controller stops.
    // The flush answers with the second one and needs no retired slot.
    g_model.Endpoints[3].State = XHCI_EP_CONTEXT_STATE_RUNNING;
    __ModelPublish();
    __PipeSubmit(pipeId, requests, 2);
    g_model.Hang = g_cancelController.CommandRing.EnqueueIndex;
    __PipeFlush(pipeId);
    CHECK(g_pipeTest.Flushes == 3 && pipe->State == USB_PIPE_FLUSHING);
    CHECK(__PipeTransferEvent(pipeId, 0, XHCI_TRB_COMPLETION_SUCCESS, 0));
    CHECK(__PipeTransferEvent(pipeId, 1, XHCI_TRB_COMPLETION_SUCCESS, 0));
    __PipeProcess();
    CHECK(g_pipeTest.Flushes == 4 && g_pipeTest.FlushStatus == OS_EOK && g_pipeTest.FlushRound == 4);
    CHECK(pipe->State == USB_PIPE_OPEN && pipe->DoneCount == 0 && g_pipeTest.Events == 2);
    // The Stop Endpoint that the flush sent still runs and leaves an empty,
    // running endpoint behind.
    g_model.Hang = -1;
    WRITE_VOLATILE(g_cancelController.Doorbells[0], 0);
    __ModelDeliver();
    __ModelDeliver();
    CHECK(endpoint->State == XHCI_ENDPOINT_RUNNING && g_model.ContextStateErrors == 0);

    __PipeTeardown(pipeId);
    __PipeFixtureTeardown();
    puts("USB pipes: flush with Stop Endpoint and with Reset Endpoint, stopped events ignored, "
         "unsent results dropped, new round after each flush passed");
}

// The device is pulled with slots on the ring and slots that still wait for
// the endpoint. Every one comes back with OS_ENOENT, and so does each later
// request. The pipe still has to be closed.
static void
__TestPipeDevicePulled(void)
{
    struct ctt_usb_pipe_request requests[8];
    USBAddress_t                address = { .DeviceAddress = 5 };
    UsbManagerPipe_t*                  pipe;
    uint32_t                    pipeId;
    uint32_t                    i;

    // First with the slots still waiting for Configure Endpoint, which the
    // model holds back.
    __PipeSetup(USBSPEED_HIGH);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH);
    pipe = __PipeGet(pipeId);
    g_model.Hang = 0;
    for (i = 0; i < 4; i++) {
        requests[i] = (struct ctt_usb_pipe_request) { .slot = i, .offset = 0, .length = 1536 };
    }
    __PipeSubmit(pipeId, requests, 4);
    CHECK(pipe->QueuedCount == 4 && g_beginCalls == 0);
    UsbPipesDeviceDetached(&g_cancelController.Base, &address);
    __PipeProcess();
    CHECK(pipe->State == USB_PIPE_GONE && pipe->QueuedCount == 0);
    // Each slot is taken back on its own here, so each result has its event.
    CHECK(g_pipeTest.ResultCount == 4);
    for (i = 0; i < 4; i++) {
        CHECK(g_pipeTest.Results[i].slot == i && g_pipeTest.Results[i].status == OS_ENOENT);
    }
    // A request after the pull is answered the same way and reaches nothing.
    __PipeSubmit(pipeId, requests, 1);
    CHECK(g_pipeTest.ResultCount == 5 && g_pipeTest.Results[4].status == OS_ENOENT && g_beginCalls == 0);
    // A flush of a pulled pipe with nothing queued answers at once.
    __PipeFlush(pipeId);
    CHECK(g_pipeTest.FlushStatus == OS_EOK && pipe->State == USB_PIPE_GONE);
    // A new device may reuse the endpoint while the old pipe is still open.
    CHECK(!__EndpointHasPipe(&g_cancelController.Base, &(struct ctt_usb_pipe) {
        .device_address = 5, .endpoint_address = 1, .direction = CTT_USB_TRANSFER_DIRECTION_IN }));
    g_model.Hang = -1;
    __PipeTeardown(pipeId);
    __PipeFixtureTeardown();

    // Then with the slots on the ring. The driver's detach stops the
    // endpoint, disables the slot and returns the slots.
    __PipeSetup(USBSPEED_HIGH);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_IN, USBSPEED_HIGH);
    pipe = __PipeGet(pipeId);
    __PipeSubmit(pipeId, requests, 4);
    __ModelDeliver();
    CHECK(g_beginCalls == 4 && pipe->QueuedCount == 4);
    UsbPipesDeviceDetached(&g_cancelController.Base, &address);
    CHECK(pipe->State == USB_PIPE_GONE && pipe->QueuedCount == 4);
    CHECK(HCIDeviceDetach(&g_cancelController.Base, &address) == OS_EOK);
    __ModelDeliver();
    __ModelDeliver();
    __ModelDeliver();
    __PipeProcess();
    CHECK(g_model.Executed[XHCI_TRB_TYPE_DISABLE_SLOT] == 1);
    CHECK(pipe->QueuedCount == 0 && g_beginCalls == 4 && g_endCalls == 4);
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.EventResults == 4);
    for (i = 0; i < 4; i++) {
        CHECK(g_pipeTest.Results[i].status == OS_ENOENT && g_pipeTest.Results[i].length == 0);
    }
    // The driver has freed the device and its endpoints.
    g_pipeDevice = NULL;
    __PipeTeardown(pipeId);
    __PipeFixtureTeardown();
    puts("USB pipes: a pulled device returns waiting and queued slots with OS_ENOENT, "
         "later requests too passed");
}

// The controller is taken down with a pipe open, and a close that cannot
// unmap a slot.
static void
__TestPipeTeardown(void)
{
    struct ctt_usb_pipe_request requests[4];
    XhciEndpoint_t*             endpoint;
    UsbManagerPipe_t*                  pipe;
    uint32_t                    pipeId;
    uint32_t                    i;

    __PipeSetup(USBSPEED_HIGH);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_OUT, USBSPEED_HIGH);
    pipe = __PipeGet(pipeId);

    // The 41st unmap fails: the close reports it and keeps the pipe, which
    // takes no more requests. The next close finishes the work.
    g_failUnmapAfter = 40;
    __PipeClose(pipeId);
    CHECK(g_pipeTest.CloseStatus == OS_EBUSY && g_unmapCalls == 40 && g_shmReleases == 0);
    CHECK(pipe->State == USB_PIPE_GONE && g_testWarningLines == 1);
    requests[0] = (struct ctt_usb_pipe_request) { .slot = 3, .offset = 0, .length = 64 };
    __PipeSubmit(pipeId, requests, 1);
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.Results[0].status == OS_ENOENT && g_beginCalls == 0);
    g_failUnmapAfter = -1;
    __PipeTeardown(pipeId);
    CHECK(g_unmapCalls == PIPE_TEST_SLOTS);
    __PipeFixtureTeardown();

    // Slots are on the ring when the manager clears the controller's
    // transfers, as the teardown of a controller does after it has halted.
    // The client hears once that its slots are free, and the pipe is gone.
    __PipeSetup(USBSPEED_HIGH);
    pipeId = __PipeOpen(CTT_USB_TRANSFER_DIRECTION_OUT, USBSPEED_HIGH);
    for (i = 0; i < 4; i++) {
        requests[i] = (struct ctt_usb_pipe_request) { .slot = i, .offset = 0, .length = 512 };
    }
    __PipeSubmit(pipeId, requests, 4);
    __ModelDeliver();
    CHECK(g_beginCalls == 4);
    endpoint = g_pipeDevice->Endpoints[2];
    CHECK(endpoint != NULL && endpoint->TransferRing.Used == 4);
    UsbManagerClearTransfers(&g_cancelController.Base);
    CHECK(g_cancelController.Base.TransactionList.head == NULL);
    CHECK(g_cancelController.Base.Pipes.head == NULL);
    CHECK(g_pipeTest.Events == 1 && g_pipeTest.EventResults == 4);
    CHECK(g_pipeTest.Results[0].status == OS_ENOENT);
    CHECK(g_endCalls == 4 && g_unmapCalls == PIPE_TEST_SLOTS && g_shmReleases == 1);
    CHECK(endpoint->Pending.head == NULL);
    __PipeFixtureTeardown();
    puts("USB pipes: a failed close keeps the pipe shut, controller teardown ends every device access "
         "and unmaps the pool passed");
}

static void
__TestPipes(void)
{
    __TestPipeOpen();
    __TestPipeFrames();
    __TestPipeRefusals();
    __TestPipeFlush();
    __TestPipeDevicePulled();
    __TestPipeTeardown();
}
