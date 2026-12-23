// Command time limits and endpoint resets of the xHCI driver, against a model
// of the command ring and the endpoint contexts that behaves like a real
// controller (xHCI 4.6 and 5.4.5):
// - The doorbell starts the ring, and the model runs commands in ring order.
//   A command at Hang never completes, so the ring stays running there.
// - Command Abort in CRCR stops the ring. The stuck command completes with
//   Command Aborted, then a Command Ring Stopped event names where the ring
//   stopped. Variants stop before the stuck command, send no events, or never
//   stop at all.
// - Reset Endpoint needs a halted endpoint, Stop Endpoint a running one and
//   Set TR Dequeue Pointer a stopped one. Anything else is refused with
//   Context State Error. Reset Endpoint and a Configure Endpoint that drops
//   and adds an endpoint set its toggle back to 0. The endpoint state is
//   written to the output device context, where the driver reads it.
// - Enable Slot gives slot MODEL_SLOT. Disable Slot for slot 0 is answered
//   with Slot Not Enabled Error. Enable Slot, Address Device and Disable Slot
//   can be made to fail with a chosen completion code, and every Disable
//   Slot can be made to get no completion (HangDisableSlot).
// Included by xhci_dma_manager_test.c, which runs the real common manager.

extern int g_testWarningLines;
extern int g_testErrorLines;
extern int g_testHalts;
extern int g_testSleeps;

#define MODEL_SLOT     1
#define MODEL_CONTEXT  64

// Completion codes (xHCI 6.4.5): USB Transaction Error, TRB Error, No Slots
// Available Error, and Slot Not Enabled Error, the answer to a command for
// slot 0.
#define MODEL_TRANSACTION_ERROR 4
#define MODEL_TRB_ERROR         5
#define MODEL_NO_SLOTS          9
#define MODEL_SLOT_NOT_ENABLED  11

struct __ModelEndpoint {
    int State;
    int HostToggle;
    int DeviceToggle;
};

static struct {
    uint16_t  Dequeue;
    int       Cycle;
    int       Hang;
    int       NoopHangs;
    int       AbortWorks;
    int       AbortBeforeStart;
    int       AbortSilent;
    // The command at Hang finishes just as the abort is written: Success with
    // a slot ID instead of Command Aborted.
    int       AbortAfterSuccess;
    // The Command Ring Stopped event carries a pointer of 0, as QEMU sends it.
    int       StopPointerZero;
    // The ring stops past the stuck command without completing it.
    int       AbortSkipsCommand;
    // With AbortBeforeStart and the stuck command at entry 0: the ring stops
    // on the Link TRB before it, and Command Ring Stopped names the Link TRB.
    int       StopAtLink;
    // Every Disable Slot gets no completion, wherever it is on the ring.
    int       HangDisableSlot;
    // When not 0, the completion code of every Enable Slot, Address Device
    // or Disable Slot of a slot that is not 0.
    uint32_t  EnableSlotCode;
    uint32_t  AddressDeviceCode;
    uint32_t  DisableSlotCode;
    // The slot ID of the last Disable Slot the model ran.
    uint8_t   LastDisabledSlot;
    int       Aborts;
    int       Doorbells;
    int       ContextStateErrors;
    int       Executed[64];
    // The add flags (input control dword 1) of the input context, read when
    // each Address Device or Configure Endpoint runs.
    uint32_t  InputAdd[8];
    int       InputAddCount;
    XhciTrb_t Events[64];
    int       EventCount;
    struct __ModelEndpoint Endpoints[32];
} g_model;

static XhciOperationalRegisters_t g_modelRegisters;
static reg32_t                    g_modelDoorbells[4];
static uint8_t                    g_modelDeviceContext[33 * MODEL_CONTEXT];
static uint8_t                    g_modelInputContext[33 * MODEL_CONTEXT];
static XhciDevice_t               g_modelDevice;
static XhciDevice_t               g_modelOther;
static XhciEndpoint_t             g_modelOut;
static XhciEndpoint_t             g_modelIn;

// The two halves of CRCR in the register model. The register is a packed
// member, so its address is taken from the offset.
static volatile reg32_t*
__ModelCrcr(void)
{
    return (volatile reg32_t*)((volatile uint8_t*)&g_modelRegisters +
        offsetof(struct XhciOperationalRegisters, CommandRingControl));
}

// Writes the endpoint states of the model to the output device context.
static void
__ModelPublish(void)
{
    for (int dci = 1; dci < 32; dci++) {
        reg32_t* context = (reg32_t*)&g_modelDeviceContext[dci * MODEL_CONTEXT];
        context[0] = (context[0] & ~7U) | (reg32_t)g_model.Endpoints[dci].State;
    }
}

// Queues a Command Completion event with a raw TRB pointer and slot ID.
static void
__ModelEventRaw(
    _In_ uint64_t parameter,
    _In_ uint32_t code,
    _In_ uint8_t  slot)
{
    CHECK(g_model.EventCount < 64);
    g_model.Events[g_model.EventCount++] = (XhciTrb_t) {
        .Parameter = parameter,
        .Status = code << 24,
        .Control = XHCI_TRB_CONTROL_SLOT_ID(slot) | XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_COMMAND_COMPLETION)
    };
}

// Queues the completion of the command TRB at index. The slot ID is the one
// a real controller reports: MODEL_SLOT for a command of the slot, 0 for a
// No Op, an aborted command and Command Ring Stopped.
static void
__ModelEventSlot(
    _In_ uint16_t index,
    _In_ uint32_t code,
    _In_ uint8_t  slot)
{
    __ModelEventRaw(g_cancelController.CommandRing.DeviceBase + (uint64_t)index * sizeof(XhciTrb_t), code, slot);
}

static void
__ModelEvent(
    _In_ uint16_t index,
    _In_ uint32_t code)
{
    __ModelEventSlot(index, code, MODEL_SLOT);
}

static uint32_t
__ModelExecute(
    _In_ uint32_t control)
{
    struct __ModelEndpoint* endpoint = &g_model.Endpoints[(control >> 16) & 0x1F];
    uint32_t                type = XHCI_TRB_CONTROL_TYPE_GET(control);
    const reg32_t*          input = (const reg32_t*)g_modelInputContext;
    uint32_t                code = XHCI_TRB_COMPLETION_SUCCESS;

    g_model.Executed[type]++;
    switch (type) {
        case XHCI_TRB_TYPE_RESET_ENDPOINT:
            if (endpoint->State != XHCI_EP_CONTEXT_STATE_HALTED) {
                code = XHCI_TRB_COMPLETION_CONTEXT_STATE_ERROR;
                break;
            }
            endpoint->State = XHCI_EP_CONTEXT_STATE_STOPPED;
            endpoint->HostToggle = 0;
            break;
        case XHCI_TRB_TYPE_STOP_ENDPOINT:
            if (endpoint->State != XHCI_EP_CONTEXT_STATE_RUNNING) {
                code = XHCI_TRB_COMPLETION_CONTEXT_STATE_ERROR;
                break;
            }
            endpoint->State = XHCI_EP_CONTEXT_STATE_STOPPED;
            break;
        case XHCI_TRB_TYPE_SET_TR_DEQUEUE:
            if (endpoint->State != XHCI_EP_CONTEXT_STATE_STOPPED) {
                code = XHCI_TRB_COMPLETION_CONTEXT_STATE_ERROR;
            }
            break;
        case XHCI_TRB_TYPE_ENABLE_SLOT:
            if (g_model.EnableSlotCode != 0) {
                code = g_model.EnableSlotCode;
            }
            break;
        case XHCI_TRB_TYPE_ADDRESS_DEVICE:
            CHECK(g_model.InputAddCount < 8);
            g_model.InputAdd[g_model.InputAddCount++] = input[1];
            if (g_model.AddressDeviceCode != 0) {
                code = g_model.AddressDeviceCode;
            }
            break;
        case XHCI_TRB_TYPE_DISABLE_SLOT:
            g_model.LastDisabledSlot = (uint8_t)XHCI_TRB_SLOT_ID(control);
            if (XHCI_TRB_SLOT_ID(control) == 0) {
                code = MODEL_SLOT_NOT_ENABLED;
            } else if (g_model.DisableSlotCode != 0) {
                code = g_model.DisableSlotCode;
            }
            break;
        case XHCI_TRB_TYPE_CONFIGURE_ENDPOINT:
            CHECK(g_model.InputAddCount < 8);
            g_model.InputAdd[g_model.InputAddCount++] = input[1];
            for (int dci = 2; dci < 32; dci++) {
                if (input[1] & (1U << dci)) {
                    g_model.Endpoints[dci].State = XHCI_EP_CONTEXT_STATE_RUNNING;
                    g_model.Endpoints[dci].HostToggle = 0;
                } else if (input[0] & (1U << dci)) {
                    g_model.Endpoints[dci].State = 0;
                }
            }
            break;
        default:
            break;
    }
    if (code == XHCI_TRB_COMPLETION_CONTEXT_STATE_ERROR) {
        g_model.ContextStateErrors++;
    }
    __ModelPublish();
    return code;
}

// Runs the commands that are ready on the ring, in order, until it reaches
// an entry the driver has not published or the stuck command.
static void
__ModelRun(void)
{
    XhciRing_t* ring = &g_cancelController.CommandRing;

    for (;;) {
        uint32_t control = ring->Trbs[g_model.Dequeue].Control;
        uint32_t type = XHCI_TRB_CONTROL_TYPE_GET(control);

        if (((control & XHCI_TRB_CONTROL_CYCLE) ? 1 : 0) != g_model.Cycle) {
            break;
        }
        if (type == XHCI_TRB_TYPE_LINK) {
            if (control & XHCI_TRB_CONTROL_TOGGLE_CYCLE) {
                g_model.Cycle ^= 1;
            }
            g_model.Dequeue = 0;
            continue;
        }
        if ((g_model.Dequeue == g_model.Hang || (g_model.HangDisableSlot && type == XHCI_TRB_TYPE_DISABLE_SLOT)) &&
            (type != XHCI_TRB_TYPE_NOOP_COMMAND || g_model.NoopHangs)) {
            break;
        }
        __ModelEventSlot(g_model.Dequeue, __ModelExecute(control),
            type == XHCI_TRB_TYPE_NOOP_COMMAND ? 0 : MODEL_SLOT);
        g_model.Dequeue++;
    }
}

// Whether the command at the model's dequeue position is a published Disable
// Slot that gets no completion (HangDisableSlot).
static bool
__ModelDisableSlotHangs(void)
{
    uint32_t control = g_cancelController.CommandRing.Trbs[g_model.Dequeue].Control;

    return g_model.HangDisableSlot && ((control & XHCI_TRB_CONTROL_CYCLE) ? 1 : 0) == g_model.Cycle &&
        XHCI_TRB_CONTROL_TYPE_GET(control) == XHCI_TRB_TYPE_DISABLE_SLOT;
}

static bool
__ModelWrite(
    _In_ volatile void* destination,
    _In_ uint32_t       value)
{
    volatile reg32_t* crcr = __ModelCrcr();

    if (destination == &g_modelDoorbells[0]) {
        g_model.Doorbells++;
        __ModelRun();
        return true;
    }
    if (destination == &crcr[1]) {
        crcr[1] = value;
        return true;
    }
    if (destination != &crcr[0]) {
        return false;
    }

    if (!(value & XHCI_OP_CRCR_COMMAND_ABORT)) {
        crcr[0] = value;
        return true;
    }
    g_model.Aborts++;
    if (!g_model.AbortWorks) {
        crcr[0] = value | XHCI_OP_CRCR_RING_RUNNING;
        return true;
    }

    // The ring stops after the command that runs now, which completes with
    // Command Aborted, or before it, which then runs when the ring restarts.
    if ((g_model.Dequeue == g_model.Hang || __ModelDisableSlotHangs()) && !g_model.AbortBeforeStart) {
        if (g_model.AbortSkipsCommand) {
            // No completion for the stuck command.
        } else if (g_model.AbortAfterSuccess) {
            g_model.Executed[XHCI_TRB_CONTROL_TYPE_GET(g_cancelController.CommandRing.Trbs[g_model.Dequeue].Control)]++;
            __ModelEventSlot(g_model.Dequeue, XHCI_TRB_COMPLETION_SUCCESS, MODEL_SLOT);
        } else if (!g_model.AbortSilent) {
            __ModelEventSlot(g_model.Dequeue, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);
        }
        g_model.Dequeue++;
        g_model.Hang = -1;
    }
    if (g_model.StopPointerZero) {
        __ModelEventRaw(0, XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED, 0);
    } else if (g_model.StopAtLink && g_model.Dequeue == 0) {
        __ModelEventSlot(g_cancelController.CommandRing.TrbCount - 1, XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED, 0);
    } else if (!g_model.AbortSilent) {
        // The pointer is the controller's dequeue pointer: the Link TRB when
        // the aborted command was the last one before it.
        __ModelEventSlot(g_model.Dequeue, XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED, 0);
    }
    crcr[0] = value & ~(uint32_t)XHCI_OP_CRCR_RING_RUNNING;
    return true;
}

// Hands every event of the model to the driver, including events that the
// handling produces (the doorbell of a restart runs commands at once).
static void
__ModelDeliver(void)
{
    for (int i = 0; i < g_model.EventCount; i++) {
        XhciTrb_t event = g_model.Events[i];
        XhciCommandHandleCompletion(&g_cancelController, &event);
    }
    g_model.EventCount = 0;
    UsbManagerProcessTransfers(&g_cancelController.Base);
}

static void
__ModelSetup(void)
{
    XhciController_t* controller = &g_cancelController;

    memset(controller, 0, sizeof(*controller));
    memset(&g_model, 0, sizeof(g_model));
    memset((void*)&g_modelRegisters, 0, sizeof(g_modelRegisters));
    memset(g_modelDoorbells, 0, sizeof(g_modelDoorbells));
    memset(g_modelDeviceContext, 0, sizeof(g_modelDeviceContext));
    memset(g_modelInputContext, 0, sizeof(g_modelInputContext));
    memset(&g_modelDevice, 0, sizeof(g_modelDevice));
    memset(&g_modelOther, 0, sizeof(g_modelOther));
    g_model.Cycle = 1;
    g_model.Hang = -1;
    g_model.AbortWorks = 1;

    controller->Base.Kind = USBCONTROLLER_KIND_XHCI;
    controller->Base.DmaContext = (struct DMAContext*)42;
    controller->OpRegisters = &g_modelRegisters;
    controller->Doorbells = g_modelDoorbells;
    controller->ContextSize = MODEL_CONTEXT;
    controller->SlotCount = 1;
    controller->Slots[MODEL_SLOT] = &g_modelDevice;
    CHECK(XhciRingInitialize((struct DMAContext*)42, &controller->CommandRing, XHCI_COMMAND_RING_ENTRIES) == OS_EOK);

    g_modelDevice.SlotId = MODEL_SLOT;
    g_modelDevice.State = XHCI_DEVICE_ADDRESSED;
    g_modelDevice.DeviceContext = g_modelDeviceContext;
    g_modelDevice.InputContext = g_modelInputContext;
    g_modelOther.SlotId = MODEL_SLOT;
    g_modelOther.State = XHCI_DEVICE_ADDRESSED;
    g_volatileWriteModel = __ModelWrite;
    g_testWarningLines = 0;
    g_testErrorLines = 0;
}

static void
__ModelTeardown(void)
{
    g_volatileWriteModel = NULL;
    CHECK(XhciRingDestroy(&g_cancelController.CommandRing) == OS_EOK);
}

static void
__Tick(
    _In_ int count)
{
    for (int i = 0; i < count; i++) {
        HciTimerCallback(&g_cancelController.Base);
    }
}

static void
__SubmitCommand(
    _In_ XhciDevice_t*        device,
    _In_ XhciEndpoint_t*      endpoint,
    _In_ enum XhciCommandType type,
    _In_ uint32_t             trbType,
    _In_ uint8_t              dci)
{
    XhciTrb_t trb = {
        .Control = XHCI_TRB_CONTROL_TYPE(trbType) | XHCI_TRB_CONTROL_SLOT_ID(MODEL_SLOT) |
            XHCI_TRB_CONTROL_EP_ID(dci)
    };

    CHECK(XhciCommandSubmit(&g_cancelController, device, endpoint, type, &trb) == OS_EOK);
}

// Queues a command behind the stuck one: a hub configuration of another
// device, whose completion is easy to see.
static void
__SubmitCommandBehind(void)
{
    g_modelOther.HubConfiguration.Pending = true;
    g_modelOther.HubConfiguration.Status = OS_EINCOMPLETE;
    __SubmitCommand(&g_modelOther, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
}

// Each command type the driver sends gets no completion. It is aborted on
// the fifth tick after it became current, its waiter learns the failure, one
// error line is printed, and the command queued behind it still runs.
static void
__TestCommandTimeoutEachType(void)
{
    static const struct {
        enum XhciCommandType Type;
        uint32_t             TrbType;
    } commands[] = {
        { XHCI_COMMAND_ENABLE_SLOT, XHCI_TRB_TYPE_ENABLE_SLOT },
        { XHCI_COMMAND_ADDRESS_DEVICE, XHCI_TRB_TYPE_ADDRESS_DEVICE },
        { XHCI_COMMAND_CONFIGURE_ENDPOINT, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT },
        { XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT },
        { XHCI_COMMAND_RESET_ENDPOINT, XHCI_TRB_TYPE_RESET_ENDPOINT },
        { XHCI_COMMAND_STOP_ENDPOINT, XHCI_TRB_TYPE_STOP_ENDPOINT },
        { XHCI_COMMAND_SET_TR_DEQUEUE, XHCI_TRB_TYPE_SET_TR_DEQUEUE },
        { XHCI_COMMAND_DISABLE_SLOT, XHCI_TRB_TYPE_DISABLE_SLOT }
    };
    XhciController_t* controller = &g_cancelController;
    volatile reg32_t* crcr;
    uint16_t          hang;
    int               lines;

    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        // A Disable Slot prints no line of its own: its detach prints one
        // when it gives up.
        lines = commands[i].Type == XHCI_COMMAND_DISABLE_SLOT ? 0 : 1;
        __ModelSetup();
        memset(&g_modelOut, 0, sizeof(g_modelOut));
        g_modelOut.SlotId = MODEL_SLOT;
        g_modelOut.DeviceContextIndex = 2;
        g_modelOut.Device = &g_modelDevice;
        g_modelOut.State = commands[i].Type == XHCI_COMMAND_CONFIGURE_ENDPOINT ?
            XHCI_ENDPOINT_CONFIGURE_PENDING : XHCI_ENDPOINT_STOP_PENDING;
        g_modelDevice.State = commands[i].Type == XHCI_COMMAND_ADDRESS_DEVICE ?
            XHCI_DEVICE_ADDRESS_PENDING : XHCI_DEVICE_ADDRESSED;
        g_modelDevice.HubConfiguration.Pending = commands[i].Type == XHCI_COMMAND_CONFIGURE_HUB;
        g_modelDevice.DetachPending = commands[i].Type == XHCI_COMMAND_DISABLE_SLOT ? 0xFF : 0;

        hang = controller->CommandRing.EnqueueIndex;
        g_model.Hang = hang;
        __SubmitCommand(&g_modelDevice, &g_modelOut, commands[i].Type, commands[i].TrbType, 2);
        __SubmitCommandBehind();
        CHECK(controller->CommandRing.Used == 2 && g_model.EventCount == 0);

        // The first tick sees the command, four more are not enough.
        __Tick(5);
        CHECK(g_model.Aborts == 0 && g_testErrorLines == 0);
        __Tick(1);
        CHECK(g_model.Aborts == 1 && g_testErrorLines == lines);
        crcr = __ModelCrcr();
        CHECK((crcr[0] & XHCI_OP_CRCR_COMMAND_ABORT) && !(crcr[0] & XHCI_OP_CRCR_RING_RUNNING));
        CHECK((crcr[0] & ~0x3FU) == (uint32_t)(controller->CommandRing.DeviceBase + hang * sizeof(XhciTrb_t)));
        CHECK(controller->Commands[hang].Type == XHCI_COMMAND_TIMED_OUT);
        CHECK(XHCI_TRB_CONTROL_TYPE_GET(controller->CommandRing.Trbs[hang].Control) == XHCI_TRB_TYPE_NOOP_COMMAND);

        // The waiter of the command learned the failure.
        switch (commands[i].Type) {
            case XHCI_COMMAND_ENABLE_SLOT:
            case XHCI_COMMAND_ADDRESS_DEVICE:
                CHECK(g_modelDevice.State == XHCI_DEVICE_FAILED);
                break;
            case XHCI_COMMAND_CONFIGURE_HUB:
                CHECK(!g_modelDevice.HubConfiguration.Pending && g_modelDevice.HubConfiguration.Status == OS_EDEVFAULT);
                break;
            case XHCI_COMMAND_DISABLE_SLOT:
                // The detach tries the Disable Slot again from the monitor.
                CHECK(g_modelDevice.DetachPending == 0 && g_modelDevice.DisableSlotFailures == 1);
                break;
            default:
                CHECK(g_modelOut.State == XHCI_ENDPOINT_FAILED);
                break;
        }

        // Command Aborted and Command Ring Stopped free the entry and start
        // the ring again, and the command behind runs.
        __ModelDeliver();
        CHECK(controller->CommandRing.Used == 0 && controller->Commands[hang].Type == XHCI_COMMAND_NONE);
        CHECK(!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EOK);
        CHECK(g_testErrorLines == lines && controller->State == XHCI_CONTROLLER_RUNNING);
        __Tick(10);
        CHECK(g_model.Aborts == 1 && g_testErrorLines == lines);
        __ModelTeardown();
    }
    puts("xHCI commands: every command type without a completion is aborted after 5 ticks, the next one runs passed");
}

// The time limit counts from the moment a command becomes current, not from
// the moment it was queued behind a slow one.
static void
__TestCommandTimeoutFromCurrent(void)
{
    XhciController_t* controller = &g_cancelController;
    uint16_t          first;

    __ModelSetup();
    first = controller->CommandRing.EnqueueIndex;
    g_model.Hang = first;
    __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
    g_modelDevice.HubConfiguration.Pending = true;
    __SubmitCommandBehind();
    __Tick(4);

    // The first command finishes, and the one behind it gets stuck.
    g_model.Hang = first + 1;
    __ModelRun();
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 1 && !g_modelDevice.HubConfiguration.Pending);
    __Tick(5);
    CHECK(g_model.Aborts == 0);
    __Tick(1);
    CHECK(g_model.Aborts == 1 && g_testErrorLines == 1);
    CHECK(!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EDEVFAULT);
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 0);
    __ModelTeardown();
    puts("xHCI commands: the time limit counts from the moment a command becomes current passed");
}

// The ring stops before the stuck command, or stops without any event. The
// command, now a No Op, runs when the ring starts again, and the one behind
// it too. Without events the monitor rings the doorbell itself.
static void
__TestCommandAbortVariants(void)
{
    XhciController_t* controller = &g_cancelController;
    int               doorbells;

    for (int silent = 0; silent < 2; silent++) {
        __ModelSetup();
        g_model.AbortBeforeStart = 1;
        g_model.AbortSilent = silent;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
        g_modelDevice.HubConfiguration.Pending = true;
        __SubmitCommandBehind();
        __Tick(6);
        CHECK(g_model.Aborts == 1 && controller->CommandRing.Used == 2);
        doorbells = g_model.Doorbells;
        __ModelDeliver();
        if (silent) {
            CHECK(controller->CommandRing.Used == 2 && g_model.Doorbells == doorbells);
            __Tick(1);
            CHECK(g_model.Doorbells == doorbells);
            __Tick(1);
            CHECK(g_model.Doorbells == doorbells + 1);
            __ModelDeliver();
        }
        CHECK(controller->CommandRing.Used == 0);
        CHECK(!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EOK);
        CHECK(g_testErrorLines == 1 && controller->State == XHCI_CONTROLLER_RUNNING);
        __ModelTeardown();
    }
    puts("xHCI commands: a ring stopped before the command, or without events, runs again passed");
}

// The abort never stops the ring, or the aborted command never finishes. The
// controller is given up: it is halted, every queued command is completed
// with an error, and new commands and transfers are refused. Each case
// prints the timed-out command and the failure, one line each.
static void
__TestCommandAbortFails(void)
{
    XhciController_t*    controller = &g_cancelController;
    UsbManagerTransfer_t transfer = { .DeviceID = 77, .Type = USBTRANSFER_TYPE_BULK };
    int                  halts;
    int                  sleeps;
    XhciTrb_t            trb = { 0 };

    for (int neverFinished = 0; neverFinished < 2; neverFinished++) {
        __ModelSetup();
        halts = g_testHalts;
        sleeps = g_testSleeps;
        g_model.AbortWorks = neverFinished;
        g_model.AbortBeforeStart = neverFinished;
        g_model.NoopHangs = neverFinished;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
        g_modelDevice.HubConfiguration.Pending = true;
        __SubmitCommandBehind();
        __Tick(6);
        if (neverFinished) {
            CHECK(controller->State == XHCI_CONTROLLER_RUNNING && g_testErrorLines == 1);
            __ModelDeliver();
            __Tick(4);
            CHECK(controller->State == XHCI_CONTROLLER_RUNNING);
            __Tick(1);
        }
        CHECK(controller->State == XHCI_CONTROLLER_HALTED && g_testHalts == halts + 1);
        // The wait for the ring to stop is bounded: 500 checks, 10 ms apart.
        CHECK(neverFinished || g_testSleeps - sleeps == XHCI_COMMAND_ABORT_CHECKS);
        CHECK(g_testErrorLines == 2 && controller->CommandRing.Used == 0);
        CHECK(!g_modelDevice.HubConfiguration.Pending && g_modelDevice.HubConfiguration.Status == OS_EDEVFAULT);
        CHECK(!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EDEVFAULT);
        CHECK(XhciCommandSubmit(controller, &g_modelDevice, NULL, XHCI_COMMAND_DISABLE_SLOT, &trb) == OS_EBUSY);
        CHECK(HCITransferQueue(&transfer) == OS_EBUSY);
        __Tick(10);
        CHECK(g_testErrorLines == 2);
        __ModelTeardown();
    }
    puts("xHCI commands: an abort that does not stop the ring gives the controller up, every waiter released passed");
}

// Sets up a device with bulk OUT 0x01 (context index 2) and bulk IN 0x81
// (index 3), both configured and running. The host and the device have
// moved one packet on each, so every toggle is 1.
static void
__SetupBulkPair(void)
{
    XhciEndpoint_t* endpoints[2] = { &g_modelOut, &g_modelIn };

    // The driver finds an endpoint through its device, so the device is on
    // the controller at the address of the endpoints.
    __ModelSetup();
    g_modelDevice.UsbAddress = 5;
    ELEMENT_INIT(&g_modelDevice.Header, 0, &g_modelDevice);
    list_append(&g_cancelController.Devices, &g_modelDevice.Header);
    for (int i = 0; i < 2; i++) {
        XhciEndpoint_t* endpoint = endpoints[i];

        memset(endpoint, 0, sizeof(*endpoint));
        endpoint->Address = (USBAddress_t) { .DeviceAddress = 5, .EndpointAddress = 1 };
        endpoint->SlotId = MODEL_SLOT;
        endpoint->DeviceContextIndex = (uint8_t)(2 + i);
        endpoint->Device = &g_modelDevice;
        endpoint->State = XHCI_ENDPOINT_RUNNING;
        endpoint->ConfiguredType = USBTRANSFER_TYPE_BULK;
        endpoint->ConfiguredSpeed = USBSPEED_HIGH;
        endpoint->ConfiguredMaxPacketSize = 512;
        list_construct(&endpoint->Pending);
        ELEMENT_INIT(&endpoint->Header, 0, endpoint);
        list_append(&g_cancelController.XhciEndpoints, &endpoint->Header);
        g_modelDevice.Endpoints[2 + i] = endpoint;
        CHECK(XhciRingInitialize((struct DMAContext*)42, &endpoint->TransferRing, XHCI_RING_TRB_COUNT) == OS_EOK);
        g_model.Endpoints[2 + i] = (struct __ModelEndpoint) {
            .State = XHCI_EP_CONTEXT_STATE_RUNNING, .HostToggle = 1, .DeviceToggle = 1
        };
    }
    __ModelPublish();
}

static void
__TeardownBulkPair(void)
{
    list_remove(&g_cancelController.Devices, &g_modelDevice.Header);
    list_remove(&g_cancelController.XhciEndpoints, &g_modelOut.Header);
    list_remove(&g_cancelController.XhciEndpoints, &g_modelIn.Header);
    CHECK(XhciRingDestroy(&g_modelOut.TransferRing) == OS_EOK);
    CHECK(XhciRingDestroy(&g_modelIn.TransferRing) == OS_EOK);
    __ModelTeardown();
}

// The reset recovery of a bulk-only device whose IN endpoint stalled: the
// device clears the halt of both endpoints (CLEAR_FEATURE), which sets its
// toggles to 0, and the host resets both of its endpoints. IN is halted and
// gets Reset Endpoint. OUT is running, and gets Stop Endpoint and a
// Configure Endpoint drop and add. No command meets a context in the wrong
// state, and afterwards both sides agree on every toggle and both endpoints
// run. The reset names IN 0x81 and OUT 0x01 with their direction bits.
static void
__TestBulkResetRecovery(void)
{
    XhciController_t* controller = &g_cancelController;
    USBAddress_t      in = { .DeviceAddress = 5, .EndpointAddress = 0x81 };
    USBAddress_t      out = { .DeviceAddress = 5, .EndpointAddress = 0x01 };

    __SetupBulkPair();
    g_model.Endpoints[3].State = XHCI_EP_CONTEXT_STATE_HALTED;
    g_modelIn.State = XHCI_ENDPOINT_HALTED;
    __ModelPublish();
    g_model.Endpoints[2].DeviceToggle = 0;
    g_model.Endpoints[3].DeviceToggle = 0;

    CHECK(HCIEndpointReset(&controller->Base, &in) == OS_EOK);
    __ModelDeliver();
    __ModelDeliver();
    CHECK(g_modelIn.State == XHCI_ENDPOINT_RUNNING && g_modelOut.State == XHCI_ENDPOINT_RUNNING);

    CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EOK);
    CHECK(g_modelOut.State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_STOP_ENDPOINT] == 1);
    __ModelDeliver();
    CHECK(g_modelOut.State == XHCI_ENDPOINT_RUNNING && controller->CommandRing.Used == 0);
    CHECK(g_model.Endpoints[2].State == XHCI_EP_CONTEXT_STATE_RUNNING);
    CHECK(g_model.Endpoints[3].State == XHCI_EP_CONTEXT_STATE_STOPPED ||
          g_model.Endpoints[3].State == XHCI_EP_CONTEXT_STATE_RUNNING);
    for (int dci = 2; dci < 4; dci++) {
        CHECK(g_model.Endpoints[dci].HostToggle == g_model.Endpoints[dci].DeviceToggle);
    }
    CHECK(g_model.ContextStateErrors == 0 && g_testErrorLines == 0 && g_testWarningLines == 0);

    // The configuration is the one the endpoint was set up with: bulk OUT,
    // 512 bytes, and the dequeue pointer of the driver's ring.
    {
        const reg32_t* context = (const reg32_t*)&g_modelInputContext[(2 + 1) * MODEL_CONTEXT];
        const reg32_t* control = (const reg32_t*)g_modelInputContext;

        CHECK(control[0] == (1U << 2) && (control[1] & (1U << 2)));
        CHECK(((context[1] >> 3) & 7) == 2 && (context[1] >> 16) == 512);
        CHECK((((uint64_t)context[3] << 32 | context[2]) & ~0xFULL) ==
              g_modelOut.TransferRing.DeviceBase + g_modelOut.TransferRing.DequeueIndex * sizeof(XhciTrb_t));
    }

    // A stopped endpoint (after a cancel the controller keeps it stopped)
    // gets only the Configure Endpoint.
    g_model.Endpoints[2].State = XHCI_EP_CONTEXT_STATE_STOPPED;
    g_model.Endpoints[2].HostToggle = 1;
    __ModelPublish();
    CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EOK);
    __ModelDeliver();
    CHECK(g_model.Executed[XHCI_TRB_TYPE_STOP_ENDPOINT] == 1 && g_model.Endpoints[2].HostToggle == 0);
    CHECK(g_modelOut.State == XHCI_ENDPOINT_RUNNING && g_model.ContextStateErrors == 0);
    __TeardownBulkPair();
    puts("xHCI endpoint reset: bulk-only recovery after an IN stall leaves both toggles in step passed");
}

// A reset of an endpoint with a pending transfer is refused with
// OS_EINPROGRESS and one line, and sends no command. A control endpoint that
// is not halted is left alone.
static void
__TestEndpointResetRefused(void)
{
    XhciController_t*        controller = &g_cancelController;
    XhciTransferDescriptor_t descriptor = { 0 };
    USBAddress_t             out = { .DeviceAddress = 5, .EndpointAddress = 0x01 };

    __SetupBulkPair();
    CHECK(XhciEndpointEnqueueTransfer(&g_modelOut, &descriptor) == OS_EOK);
    CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EINPROGRESS);
    CHECK(g_testWarningLines == 1 && controller->CommandRing.Used == 0);
    // A client that asks again gets the same answer, and no second line.
    CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EINPROGRESS);
    CHECK(g_testWarningLines == 1);
    CHECK(g_modelOut.State == XHCI_ENDPOINT_RUNNING);
    XhciEndpointDequeueTransfer(&g_modelOut, &descriptor);

    g_modelOut.DeviceContextIndex = 1;
    CHECK(XhciEndpointReset(controller, &g_modelOut) == OS_EOK);
    CHECK(controller->CommandRing.Used == 0);
    g_modelOut.DeviceContextIndex = 2;

    // OUT 0x01 is halted, and the reset names IN 0x81 with its direction
    // bit. It reaches IN, not the halted endpoint of the same number.
    g_modelOut.State = XHCI_ENDPOINT_HALTED;
    g_model.Endpoints[2].State = XHCI_EP_CONTEXT_STATE_HALTED;
    __ModelPublish();
    CHECK(HCIEndpointReset(&controller->Base, &(USBAddress_t) { .DeviceAddress = 5, .EndpointAddress = 0x81 })
          == OS_EOK);
    CHECK(g_modelIn.State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING && g_modelOut.State == XHCI_ENDPOINT_HALTED);
    __ModelDeliver();
    CHECK(g_modelIn.State == XHCI_ENDPOINT_RUNNING && g_model.Endpoints[3].HostToggle == 0);
    CHECK(g_model.Endpoints[2].HostToggle == 1 && g_model.ContextStateErrors == 0);
    __TeardownBulkPair();
    puts("xHCI endpoint reset: refused with transfers pending, control endpoints left alone, IN 0x81 found by "
         "its direction passed");
}

// The Command Ring Stopped event names the Link TRB (the aborted command was
// the last before it) or carries a pointer of 0. Either way the ring starts
// again and the command behind the aborted one completes normally, without
// waiting for a time limit of its own.
static void
__TestCommandRingStoppedPointers(void)
{
    XhciController_t* controller = &g_cancelController;

    for (int zero = 0; zero < 2; zero++) {
        __ModelSetup();
        g_model.StopPointerZero = zero;
        if (!zero) {
            // Move the ring so the aborted command is the last before the
            // Link TRB, and the command behind it wraps to entry 0.
            // The entries before it hold the first lap's TRBs, with cycle
            // bit 1, which is old once the ring has wrapped.
            for (uint16_t i = 0; i < controller->CommandRing.TrbCount - 2; i++) {
                controller->CommandRing.Trbs[i].Control = XHCI_TRB_CONTROL_CYCLE |
                    XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND);
            }
            controller->CommandRing.EnqueueIndex = controller->CommandRing.TrbCount - 2;
            controller->CommandRing.DequeueIndex = controller->CommandRing.TrbCount - 2;
            g_model.Dequeue = controller->CommandRing.TrbCount - 2;
        }
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
        g_modelDevice.HubConfiguration.Pending = true;
        __SubmitCommandBehind();
        __Tick(6);
        CHECK(g_model.Aborts == 1 && g_testErrorLines == 1);
        __ModelDeliver();
        CHECK(controller->CommandRing.Used == 0);
        CHECK(!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EOK);
        __Tick(10);
        CHECK(g_model.Aborts == 1 && g_testErrorLines == 1 && controller->State == XHCI_CONTROLLER_RUNNING);
        __ModelTeardown();
    }
    puts("xHCI commands: Command Ring Stopped at the Link TRB or with pointer 0 starts the ring again passed");
}

// The ring stops past the stuck command without completing it. Its entry is
// freed by the Command Ring Stopped event that names the Link TRB after it,
// or, when that event carries pointer 0, by the completion of the command
// behind it.
static void
__TestSkippedAbortedCommand(void)
{
    XhciController_t* controller = &g_cancelController;

    for (int zero = 0; zero < 2; zero++) {
        __ModelSetup();
        g_model.AbortSkipsCommand = 1;
        g_model.StopPointerZero = zero;
        for (uint16_t i = 0; i < controller->CommandRing.TrbCount - 2; i++) {
            controller->CommandRing.Trbs[i].Control = XHCI_TRB_CONTROL_CYCLE |
                XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND);
        }
        controller->CommandRing.EnqueueIndex = controller->CommandRing.TrbCount - 2;
        controller->CommandRing.DequeueIndex = controller->CommandRing.TrbCount - 2;
        g_model.Dequeue = controller->CommandRing.TrbCount - 2;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
        g_modelDevice.HubConfiguration.Pending = true;
        if (zero) {
            __SubmitCommandBehind();
        }
        __Tick(6);
        CHECK(g_model.Aborts == 1);
        __ModelDeliver();
        CHECK(controller->CommandRing.Used == 0);
        CHECK(!zero || (!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EOK));
        __ModelTeardown();
    }
    puts("xHCI commands: an aborted command the ring passed without a completion is freed passed");
}

// The ring stops on the Link TRB, before the stuck command at entry 0 that
// it has not started, and Command Ring Stopped names the Link TRB. The
// controller goes on at entry 0, so that entry is kept until its No Op
// completes. The command behind it then runs.
static void
__TestCommandRingStoppedAtLink(void)
{
    XhciController_t* controller = &g_cancelController;
    int               events;

    __ModelSetup();
    g_model.AbortBeforeStart = 1;
    g_model.StopAtLink = 1;
    for (uint16_t i = 0; i < controller->CommandRing.TrbCount - 2; i++) {
        controller->CommandRing.Trbs[i].Control = XHCI_TRB_CONTROL_CYCLE |
            XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND);
    }
    controller->CommandRing.EnqueueIndex = controller->CommandRing.TrbCount - 2;
    controller->CommandRing.DequeueIndex = controller->CommandRing.TrbCount - 2;
    g_model.Dequeue = controller->CommandRing.TrbCount - 2;

    // The last command before the Link TRB completes. The next one wraps to
    // entry 0 and gets no completion.
    __SubmitCommandBehind();
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 0 && controller->CommandRing.DequeueIndex == 0);
    CHECK(g_modelOther.HubConfiguration.Status == OS_EOK);
    g_model.Hang = 0;
    __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_CONFIGURE_HUB, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT, 0);
    g_modelDevice.HubConfiguration.Pending = true;
    __SubmitCommandBehind();
    __Tick(6);
    CHECK(g_model.Aborts == 1 && g_model.EventCount == 1);

    // Command Ring Stopped alone: entry 0 is kept, and the doorbell runs the
    // No Op and the command behind it.
    events = g_model.EventCount;
    XhciCommandHandleCompletion(controller, &g_model.Events[0]);
    CHECK(controller->CommandRing.Used == 2 && controller->Commands[0].Type == XHCI_COMMAND_TIMED_OUT);
    CHECK(g_model.EventCount == events + 2);
    memmove(&g_model.Events[0], &g_model.Events[1], (size_t)(g_model.EventCount - 1) * sizeof(XhciTrb_t));
    g_model.EventCount--;
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 0);
    CHECK(!g_modelOther.HubConfiguration.Pending && g_modelOther.HubConfiguration.Status == OS_EOK);
    __ModelTeardown();
    puts("xHCI commands: Command Ring Stopped at the Link TRB keeps the entry the ring goes to next passed");
}

// An Enable Slot finishes just as the abort is written: its Success with a
// slot ID arrives after the waiter was told it failed. The slot is given
// back with Disable Slot, whose completion frees its entry.
static void
__TestLateEnableSlot(void)
{
    XhciController_t* controller = &g_cancelController;

    __ModelSetup();
    g_model.AbortAfterSuccess = 1;
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    g_modelDevice.State = XHCI_DEVICE_ENABLE_PENDING;
    __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_ENABLE_SLOT, XHCI_TRB_TYPE_ENABLE_SLOT, 0);
    __Tick(6);
    CHECK(g_model.Aborts == 1 && g_modelDevice.State == XHCI_DEVICE_FAILED && g_modelDevice.SlotId == MODEL_SLOT);
    __ModelDeliver();
    CHECK(g_model.Executed[XHCI_TRB_TYPE_DISABLE_SLOT] == 1);
    CHECK(controller->CommandRing.Used == 0 && g_testErrorLines == 1);

    // A Disable Slot of the same device that times out is aborted too,
    // without a line: its detach prints one only when it gives up.
    g_model.AbortAfterSuccess = 0;
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    g_modelDevice.DetachPending = 0xFF;
    __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_DISABLE_SLOT, XHCI_TRB_TYPE_DISABLE_SLOT, 0);
    __Tick(6);
    CHECK(g_model.Aborts == 2 && g_testErrorLines == 1 && g_modelDevice.DetachPending == 0);
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 0);

    // Another command of the same device that times out prints no second
    // line: the device has printed its line.
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    __SubmitCommand(&g_modelDevice, NULL, XHCI_COMMAND_STOP_ENDPOINT, XHCI_TRB_TYPE_STOP_ENDPOINT, 2);
    __Tick(6);
    CHECK(g_model.Aborts == 3 && g_testErrorLines == 1);
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 0);
    __ModelTeardown();
    puts("xHCI commands: a late Success of a timed-out Enable Slot gives its slot back passed");
}

// The Stop Endpoint of a toggle reset times out. Its failure marks the
// endpoint FAILED and fails what waits for it. The Configure Endpoint queued
// behind it still runs, and its Success leaves the endpoint running with the
// toggle at 0, as the controller reports it.
static void
__TestToggleResetStopTimeout(void)
{
    XhciController_t* controller = &g_cancelController;
    USBAddress_t      out = { .DeviceAddress = 5, .EndpointAddress = 0x01 };

    __SetupBulkPair();
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EOK);
    CHECK(g_modelOut.State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING && controller->CommandRing.Used == 2);
    __Tick(6);
    CHECK(g_model.Aborts == 1 && g_modelOut.State == XHCI_ENDPOINT_FAILED);
    __ModelDeliver();
    CHECK(controller->CommandRing.Used == 0 && g_modelOut.State == XHCI_ENDPOINT_RUNNING);
    CHECK(g_model.Endpoints[2].HostToggle == 0 && g_model.ContextStateErrors == 0);
    __TeardownBulkPair();
    puts("xHCI endpoint reset: a timed-out Stop Endpoint, then the Configure Endpoint runs the endpoint again passed");
}

// The controller is given up while an endpoint has a transfer queued: the
// abort of a stuck command does not stop the ring. The transfer is answered
// with an error, its buffer is given back to the CPU and the endpoint holds
// nothing.
static void
__TestControllerFailedPendingTransfers(void)
{
    struct __RecoveryFixture fixture;
    UsbManagerTransfer_t     transfer;
    XhciController_t*        controller = &g_cancelController;
    XhciTrb_t                trb = {
        .Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_CONFIGURE_ENDPOINT) | XHCI_TRB_CONTROL_SLOT_ID(1)
    };

    __InitializeRecovery(&fixture, &transfer, false);
    memset(&g_model, 0, sizeof(g_model));
    memset((void*)&g_modelRegisters, 0, sizeof(g_modelRegisters));
    g_model.Hang = -1;
    controller->OpRegisters = &g_modelRegisters;
    g_volatileWriteModel = __ModelWrite;
    g_testErrorLines = 0;

    // The fixture's doorbell is not the model's, so the command never runs.
    fixture.Device.HubConfiguration.Pending = true;
    CHECK(XhciCommandSubmit(controller, &fixture.Device, NULL, XHCI_COMMAND_CONFIGURE_HUB, &trb) == OS_EOK);
    CHECK(fixture.Endpoint.Pending.head != NULL && transfer.Dma.HardwareActive);
    __Tick(6);
    CHECK(controller->State == XHCI_CONTROLLER_HALTED && g_testErrorLines == 2);
    CHECK(fixture.Endpoint.Pending.head == NULL && fixture.Endpoint.State == XHCI_ENDPOINT_FAILED);
    CHECK(!transfer.Dma.HardwareActive && !transfer.Dma.DeviceOwned);
    CHECK(g_notifications == 1 && g_lastResult == USBTRANSFERCODE_INVALID);
    g_volatileWriteModel = NULL;
    __DestroyRecovery(&fixture);
    puts("xHCI commands: a controller given up answers the queued transfers and gives their buffers back passed");
}

// A reset of a running endpoint while an Address Device or a Configure
// Endpoint of the same device waits on the ring is refused with OS_EBUSY and
// one line. The input context of the queued command is the one the
// controller reads when it runs it.
static void
__TestResetInputContextBusy(void)
{
    static const struct {
        enum XhciCommandType Type;
        uint32_t             TrbType;
    } commands[] = {
        { XHCI_COMMAND_ADDRESS_DEVICE, XHCI_TRB_TYPE_ADDRESS_DEVICE },
        { XHCI_COMMAND_CONFIGURE_ENDPOINT, XHCI_TRB_TYPE_CONFIGURE_ENDPOINT }
    };
    XhciController_t* controller = &g_cancelController;
    USBAddress_t      out = { .DeviceAddress = 5, .EndpointAddress = 0x01 };
    const uint32_t    queuedAdd = XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_DCI(4);

    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        __SetupBulkPair();
        ((reg32_t*)g_modelInputContext)[1] = queuedAdd;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        __SubmitCommand(&g_modelDevice, NULL, commands[i].Type, commands[i].TrbType, 0);

        // No transfer is pending, so only the input context is in the way.
        CHECK(g_modelOut.Pending.head == NULL);
        CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EBUSY);
        CHECK(g_testWarningLines == 1 && controller->CommandRing.Used == 1);
        CHECK(g_modelOut.State == XHCI_ENDPOINT_RUNNING);

        // The controller gets to the queued command now.
        g_model.Hang = -1;
        __ModelRun();
        CHECK(g_model.InputAddCount == 1 && g_model.InputAdd[0] == queuedAdd);
        __ModelDeliver();
        CHECK(controller->CommandRing.Used == 0 && g_model.Executed[XHCI_TRB_TYPE_STOP_ENDPOINT] == 0);
        __TeardownBulkPair();
    }
    puts("xHCI endpoint reset: refused while a queued command of the device uses its input context passed");
}

// Two endpoints of one device are configured back to back. The second waits
// while the controller has not run the first, which reads its own input
// context. After the first completes, the second is configured with its own.
static void
__TestConfigureEndpointsInTurn(void)
{
    XhciController_t*    controller = &g_cancelController;
    UsbManagerTransfer_t outTransfer = {
        .Type = USBTRANSFER_TYPE_BULK, .Direction = USBTRANSFER_DIRECTION_OUT,
        .Speed = USBSPEED_HIGH, .MaxPacketSize = 512
    };
    UsbManagerTransfer_t inTransfer = outTransfer;

    inTransfer.Direction = USBTRANSFER_DIRECTION_IN;
    __SetupBulkPair();
    g_modelOut.State = XHCI_ENDPOINT_UNCONFIGURED;
    g_modelIn.State = XHCI_ENDPOINT_UNCONFIGURED;
    g_model.Hang = controller->CommandRing.EnqueueIndex;

    CHECK(XhciDeviceConfigureEndpoint(controller, &g_modelDevice, &g_modelOut, &outTransfer) == OS_EINCOMPLETE);
    CHECK(g_modelOut.State == XHCI_ENDPOINT_CONFIGURE_PENDING);
    CHECK(XhciDeviceConfigureEndpoint(controller, &g_modelDevice, &g_modelIn, &inTransfer) == OS_EINCOMPLETE);
    CHECK(g_modelIn.State == XHCI_ENDPOINT_UNCONFIGURED && controller->CommandRing.Used == 1);

    g_model.Hang = -1;
    __ModelRun();
    CHECK(g_model.InputAddCount == 1 && g_model.InputAdd[0] == (XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_DCI(2)));
    __ModelDeliver();
    CHECK(g_modelOut.State == XHCI_ENDPOINT_RUNNING && controller->CommandRing.Used == 0);

    CHECK(XhciDeviceConfigureEndpoint(controller, &g_modelDevice, &g_modelIn, &inTransfer) == OS_EINCOMPLETE);
    CHECK(g_model.InputAddCount == 2 && g_model.InputAdd[1] == (XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_DCI(3)));
    __ModelDeliver();
    CHECK(g_modelIn.State == XHCI_ENDPOINT_RUNNING && controller->CommandRing.Used == 0);
    CHECK(g_model.ContextStateErrors == 0 && g_testErrorLines == 0);
    __TeardownBulkPair();
    puts("xHCI commands: a second Configure Endpoint of a device waits for the first passed");
}

// A device whose Enable Slot timed out has no slot. Its detach sends no
// Disable Slot and releases the device at once. While the Enable Slot is
// still queued the device is kept, as the command's completion uses it.
static void
__TestDetachWithoutSlot(void)
{
    XhciController_t* controller = &g_cancelController;
    USBAddress_t      address = { .PortAddress = 3 };
    XhciDevice_t*     device;

    for (int queued = 0; queued < 2; queued++) {
        __ModelSetup();
        device = calloc(1, sizeof(*device));
        CHECK(device != NULL);
        device->PortAddress = 3;
        device->State = XHCI_DEVICE_ENABLE_PENDING;
        ELEMENT_INIT(&device->Header, 0, device);
        list_append(&controller->Devices, &device->Header);
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        __SubmitCommand(device, NULL, XHCI_COMMAND_ENABLE_SLOT, XHCI_TRB_TYPE_ENABLE_SLOT, 0);

        if (queued) {
            CHECK(HCIDeviceDetach(&controller->Base, &address, NULL) == OS_EOK);
            CHECK(controller->Devices.head == &device->Header && device->SlotId == 0);
            list_remove(&controller->Devices, &device->Header);
            free(device);
            __ModelTeardown();
            continue;
        }

        __Tick(6);
        CHECK(g_model.Aborts == 1 && device->State == XHCI_DEVICE_FAILED && device->SlotId == 0);
        __ModelDeliver();
        CHECK(controller->CommandRing.Used == 0);
        CHECK(HCIDeviceDetach(&controller->Base, &address, NULL) == OS_EOK);
        CHECK(controller->Devices.head == NULL && controller->CommandRing.Used == 0);
        CHECK(g_model.Executed[XHCI_TRB_TYPE_DISABLE_SLOT] == 0);
        __ModelTeardown();
    }
    puts("xHCI commands: a device without a slot is released at its detach, not while its Enable Slot is queued "
         "passed");
}

// A device is detached while the reset of one of its endpoints waits on the
// ring. The detach goes on when the Configure Endpoint of the reset
// completes: the driver then queues Disable Slot.
static void
__TestDetachDuringToggleReset(void)
{
    XhciController_t* controller = &g_cancelController;
    USBAddress_t      out = { .DeviceAddress = 5, .EndpointAddress = 0x01 };
    USBAddress_t      address = { .DeviceAddress = 5 };
    reg64_t           dcbaa[2] = { 0 };

    __SetupBulkPair();
    controller->DCBaa = dcbaa;
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    CHECK(HCIEndpointReset(&controller->Base, &out) == OS_EOK);
    CHECK(g_modelOut.State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING && controller->CommandRing.Used == 2);

    CHECK(HCIDeviceDetach(&controller->Base, &address, NULL) == OS_EOK);
    CHECK(g_modelDevice.State == XHCI_DEVICE_DETACHING && g_modelDevice.DetachPending == 1);
    CHECK(controller->CommandRing.Used == 2);

    // The Disable Slot that follows stays on the ring, so the device and its
    // endpoints are not destroyed here.
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    __ModelRun();
    __ModelDeliver();
    CHECK(g_modelOut.State == XHCI_ENDPOINT_RUNNING && g_modelDevice.DetachPending == 0xFF);
    CHECK(controller->CommandRing.Used == 1);
    CHECK(controller->Commands[controller->CommandRing.DequeueIndex].Type == XHCI_COMMAND_DISABLE_SLOT);
    __TeardownBulkPair();
    puts("xHCI endpoint reset: a detach waits for the reset and goes on when it completes passed");
}

static reg64_t             g_modelDcbaa[2];
static XhciPortRegisters_t g_modelPorts[8];

// Creates a device the way the first transfer to root port 3 does
// (XhciDeviceEnsure): its contexts and its default endpoint are allocated,
// Enable Slot is queued, and the transfer is the device's first transfer.
// The transfer is kept out of the manager's queues, so only the driver
// answers it. Port 3 is connected and enabled, so a detach would stop the
// endpoints of a device that has a slot. Slot MODEL_SLOT is free.
static XhciDevice_t*
__ModelEnsureDevice(
    _Out_ UsbManagerTransfer_t* transfer)
{
    XhciController_t* controller = &g_cancelController;
    XhciEndpoint_t*   endpoint;
    XhciDevice_t*     device = NULL;

    memset(g_modelDcbaa, 0, sizeof(g_modelDcbaa));
    memset((void*)g_modelPorts, 0, sizeof(g_modelPorts));
    g_modelPorts[3].StatusControl = XHCI_PORT_STATUS_CONNECTED | XHCI_PORT_STATUS_ENABLED;
    controller->Slots[MODEL_SLOT] = NULL;
    controller->DCBaa = g_modelDcbaa;
    controller->Ports = g_modelPorts;
    controller->Base.PortCount = 8;
    *transfer = (UsbManagerTransfer_t) {
        .Type = USBTRANSFER_TYPE_CONTROL, .Direction = USBTRANSFER_DIRECTION_IN,
        .Speed = USBSPEED_FULL, .MaxPacketSize = 8, .Address = { .PortAddress = 3 }
    };
    endpoint = XhciEndpointGetOrCreate(controller, transfer);
    CHECK(endpoint != NULL && endpoint->DeviceContextIndex == 1);
    CHECK(XhciDeviceEnsure(controller, transfer, endpoint, &device) == OS_EINCOMPLETE);
    CHECK(device != NULL && device->InitTransfer == transfer && device->State == XHCI_DEVICE_ENABLE_PENDING);
    return device;
}

// A device is detached while its Enable Slot is queued. The detach answers
// the first transfer at once and queues nothing: no Disable Slot for slot 0,
// and no Stop Endpoint, though the port is still enabled. The device stays
// DETACHING until the Enable Slot completes. With Success the slot is
// recorded, no Address Device is sent, and Disable Slot is queued for that
// slot, after which the device is released. When the Enable Slot fails,
// times out or names a slot that another device holds, the device has no
// slot and is released at once, without Disable Slot.
static void
__TestDetachDuringEnableSlot(void)
{
    XhciController_t*    controller = &g_cancelController;
    UsbManagerTransfer_t transfer;
    XhciDevice_t*        device;
    int                  maps;

    for (int result = 0; result < 4; result++) {
        __ModelSetup();
        maps = g_maps;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        g_model.HangDisableSlot = 1;
        device = __ModelEnsureDevice(&transfer);
        CHECK(g_maps == maps + 3 && controller->CommandRing.Used == 1);

        CHECK(HCIDeviceDetach(&controller->Base, &transfer.Address, NULL) == OS_EOK);
        CHECK(device->State == XHCI_DEVICE_DETACHING && device->SlotId == 0 && device->InitTransfer == NULL);
        CHECK(transfer.State == USBTRANSFER_STATE_CLEANUP && transfer.ResultCode == USBTRANSFERCODE_INVALID);
        UsbManagerForgetTransferWork(&transfer);
        CHECK(controller->CommandRing.Used == 1 && controller->Devices.head == &device->Header);

        if (result == 0) {
            g_model.Hang = -1;
            __ModelRun();
            __ModelDeliver();
            CHECK(device->State == XHCI_DEVICE_DETACHING && device->SlotId == MODEL_SLOT);
            CHECK(controller->Slots[MODEL_SLOT] == device && g_model.Executed[XHCI_TRB_TYPE_ADDRESS_DEVICE] == 0);
            CHECK(controller->CommandRing.Used == 1);
            CHECK(controller->Commands[controller->CommandRing.DequeueIndex].Type == XHCI_COMMAND_DISABLE_SLOT);
            g_model.HangDisableSlot = 0;
            __ModelRun();
            __ModelDeliver();
            CHECK(g_model.LastDisabledSlot == MODEL_SLOT && controller->Slots[MODEL_SLOT] == NULL);
        } else if (result == 1) {
            g_model.EnableSlotCode = MODEL_NO_SLOTS;
            g_model.Hang = -1;
            __ModelRun();
            __ModelDeliver();
        } else if (result == 2) {
            __Tick(6);
            CHECK(g_model.Aborts == 1 && controller->Devices.head == NULL);
            __ModelDeliver();
        } else {
            controller->Slots[MODEL_SLOT] = &g_modelOther;
            g_model.Hang = -1;
            __ModelRun();
            __ModelDeliver();
            CHECK(controller->Slots[MODEL_SLOT] == &g_modelOther);
        }
        CHECK(controller->Devices.head == NULL && controller->XhciEndpoints.head == NULL);
        CHECK(controller->CommandRing.Used == 0 && g_maps == maps);
        CHECK(g_model.Executed[XHCI_TRB_TYPE_DISABLE_SLOT] == (result == 0 ? 1 : 0));
        CHECK(g_model.Executed[XHCI_TRB_TYPE_STOP_ENDPOINT] == 0 && g_model.Executed[XHCI_TRB_TYPE_ADDRESS_DEVICE] == 0);
        CHECK(g_testErrorLines == (result == 1 || result == 2 ? 1 : 0));
        __ModelTeardown();
    }
    puts("xHCI detach: held while Enable Slot is queued, then Disable Slot for the real slot or release at once "
         "passed");
}

// A device is detached while its Address Device (SET_ADDRESS) is queued, and
// the port is gone, so Disable Slot is queued behind it at once. The
// SET_ADDRESS transfer is answered at the detach. Whether the Address Device
// then succeeds or fails, the device stays DETACHING. The first Disable Slot
// fails, and the monitor sends it again, which it only does for a device that
// is still DETACHING. A failed Disable Slot prints no line.
static void
__TestDetachDuringAddressDevice(void)
{
    XhciController_t*    controller = &g_cancelController;
    UsbManagerTransfer_t transfer;
    UsbManagerTransfer_t setAddress;
    XhciDevice_t*        device;
    int                  maps;

    for (int fail = 0; fail < 2; fail++) {
        __ModelSetup();
        maps = g_maps;
        device = __ModelEnsureDevice(&transfer);
        __ModelDeliver();
        CHECK(device->State == XHCI_DEVICE_DEFAULT && device->SlotId == MODEL_SLOT && device->InitTransfer == NULL);

        g_modelPorts[3].StatusControl = 0;
        setAddress = transfer;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        CHECK(XhciDeviceSetAddress(controller, device, &setAddress) == OS_EINCOMPLETE);
        CHECK(HCIDeviceDetach(&controller->Base, &transfer.Address, NULL) == OS_EOK);
        CHECK(device->AddressTransfer == NULL && setAddress.State == USBTRANSFER_STATE_CLEANUP &&
              setAddress.ResultCode == USBTRANSFERCODE_INVALID);
        UsbManagerForgetTransferWork(&setAddress);
        CHECK(controller->CommandRing.Used == 2);

        g_model.AddressDeviceCode = fail ? MODEL_TRANSACTION_ERROR : 0;
        g_model.DisableSlotCode = MODEL_TRB_ERROR;
        g_model.Hang = -1;
        __ModelRun();
        __ModelDeliver();
        CHECK(device->State == XHCI_DEVICE_DETACHING && device->DisableSlotFailures == 1);
        CHECK(controller->CommandRing.Used == 0 && controller->RecoveryPending);

        g_model.DisableSlotCode = 0;
        __Tick(1);
        __ModelDeliver();
        CHECK(controller->Devices.head == NULL && g_maps == maps);
        CHECK(g_model.Executed[XHCI_TRB_TYPE_DISABLE_SLOT] == 2 && g_testErrorLines == fail);
        __ModelTeardown();
    }
    puts("xHCI detach: a completion of Address Device leaves the device DETACHING passed");
}

// Slot Not Enabled Error on Disable Slot means the slot is off already. The
// detach counts it as done: the device is released, without a retry or a
// line.
static void
__TestDisableSlotNotEnabled(void)
{
    XhciController_t*    controller = &g_cancelController;
    UsbManagerTransfer_t transfer;
    XhciDevice_t*        device;
    int                  maps;

    __ModelSetup();
    maps = g_maps;
    device = __ModelEnsureDevice(&transfer);
    __ModelDeliver();
    CHECK(device->State == XHCI_DEVICE_DEFAULT);
    g_modelPorts[3].StatusControl = 0;
    g_model.DisableSlotCode = MODEL_SLOT_NOT_ENABLED;
    CHECK(HCIDeviceDetach(&controller->Base, &transfer.Address, NULL) == OS_EOK);
    __ModelDeliver();
    CHECK(controller->Devices.head == NULL && controller->Slots[MODEL_SLOT] == NULL && g_maps == maps);
    CHECK(!controller->RecoveryPending && g_testErrorLines == 0);
    __Tick(2);
    CHECK(g_model.Executed[XHCI_TRB_TYPE_DISABLE_SLOT] == 1);
    __ModelTeardown();
    puts("xHCI detach: Slot Not Enabled on Disable Slot counts as done passed");
}

// Moves the device and endpoint of a recovery fixture to the heap, as the
// release of a device frees them, and gives the device its contexts.
static XhciDevice_t*
__RecoveryDeviceOnHeap(
    _In_ struct __RecoveryFixture* fixture,
    _In_ UsbManagerTransfer_t*     transfer,
    _In_ reg64_t*                  dcbaa)
{
    XhciController_t*         controller = &g_cancelController;
    XhciDevice_t*             device = malloc(sizeof(*device));
    XhciEndpoint_t*           endpoint = malloc(sizeof(*endpoint));
    XhciTransferDescriptor_t* descriptor = transfer->RootElement;

    CHECK(device != NULL && endpoint != NULL);
    *device = fixture->Device;
    *endpoint = fixture->Endpoint;
    endpoint->Device = device;
    device->Endpoints[3] = endpoint;
    descriptor->Endpoint = endpoint;
    list_construct(&controller->Devices);
    list_construct(&controller->XhciEndpoints);
    ELEMENT_INIT(&device->Header, 0, device);
    ELEMENT_INIT(&endpoint->Header, 0, endpoint);
    list_append(&controller->Devices, &device->Header);
    list_append(&controller->XhciEndpoints, &endpoint->Header);
    controller->Slots[1] = device;
    controller->DCBaa = dcbaa;
    CHECK(XhciDmaAllocate((struct DMAContext*)42, 4096, &device->DeviceContextDMA,
        &device->DeviceContextDeviceAddress, NULL) == OS_EOK);
    CHECK(XhciDmaAllocate((struct DMAContext*)42, 4096, &device->InputContextDMA,
        &device->InputContextDeviceAddress, NULL) == OS_EOK);
    dcbaa[1] = device->DeviceContextDeviceAddress;
    return device;
}

// Disable Slot keeps failing: XHCI_DISABLE_SLOT_ATTEMPTS attempts, one per
// monitor tick, then the detach gives up with one error line, whether the
// command fails with an error code or times out. The slot stays reserved,
// no command reaches it again, and the lookups by address no longer find
// the device or its endpoint. A transfer the controller cannot reach (it
// stalled before the detach) is answered at once. A transfer still on the
// hardware keeps its buffer until the controller is given up. Teardown then
// frees the contexts and the ring of the device.
static void
__TestDisableSlotGivenUp(void)
{
    struct __RecoveryFixture fixture;
    UsbManagerTransfer_t     transfer;
    XhciController_t*        controller = &g_cancelController;
    XhciDevice_t*            device;
    XhciEndpoint_t*          endpoint;
    reg64_t                  dcbaa[2] = { 0 };
    XhciTrb_t                trb = { 0 };
    unsigned int             notifications;
    XhciDevice_t*            hub;
    XhciDevice_t*            other;
    USBAddress_t             hubAddress = { .HubAddress = 0, .PortAddress = 7, .DeviceAddress = 9 };

    for (int timeouts = 0; timeouts < 2; timeouts++) {
        __InitializeRecovery(&fixture, &transfer, false);
        if (!timeouts) {
            // The transfer stalls: the endpoint halts, and the controller
            // has no TRB of it to run.
            __CompleteRecoveryTransfer(&transfer, 6);
            CHECK(transfer.State == USBTRANSFER_STATE_STALLED && !transfer.Dma.HardwareActive);
        }
        device = __RecoveryDeviceOnHeap(&fixture, &transfer, dcbaa);
        endpoint = device->Endpoints[3];
        memset(&g_model, 0, sizeof(g_model));
        memset((void*)&g_modelRegisters, 0, sizeof(g_modelRegisters));
        g_model.Hang = -1;
        g_model.AbortWorks = 1;
        controller->OpRegisters = &g_modelRegisters;
        g_volatileWriteModel = __ModelWrite;
        g_testErrorLines = 0;
        g_testWarningLines = 0;
        notifications = g_notifications;

        // The port is gone (RootPort 0), so no endpoint is stopped and
        // Disable Slot is queued at once.
        CHECK(HCIDeviceDetach(&controller->Base, &transfer.Address, NULL) == OS_EOK);
        for (unsigned int attempt = 1; attempt <= 3; attempt++) {
            CHECK(controller->CommandRing.Used == 1);
            CHECK(controller->Commands[controller->CommandRing.DequeueIndex].Type == XHCI_COMMAND_DISABLE_SLOT);
            if (timeouts) {
                // The fixture's doorbell is not the model's, so the command
                // never runs. The abort's Command Aborted frees its entry.
                __Tick(6);
                CHECK(g_model.Aborts == (int)attempt);
                __CompleteRecoveryCommand(XHCI_TRB_COMPLETION_COMMAND_ABORTED);
                g_model.EventCount = 0;
            } else {
                __CompleteRecoveryCommand(MODEL_TRB_ERROR);
            }
            CHECK(device->DisableSlotFailures == attempt && g_testErrorLines == (attempt == 3 ? 1 : 0));
            if (attempt < 3) {
                CHECK(device->State == XHCI_DEVICE_DETACHING);
                if (!timeouts) {
                    CHECK(controller->CommandRing.Used == 0 && controller->RecoveryPending);
                    __Tick(1);
                }
            }
        }

        CHECK(device->State == XHCI_DEVICE_DETACH_FAILED && controller->CommandRing.Used == 0);
        CHECK(controller->Slots[1] == device && dcbaa[1] == device->DeviceContextDeviceAddress);
        __Tick(10);
        CHECK(controller->CommandRing.Used == 0 && g_testErrorLines == 1 && g_testWarningLines == 0);
        CHECK(XhciCommandSubmit(controller, device, NULL, XHCI_COMMAND_DISABLE_SLOT, &trb) == OS_EBUSY);
        CHECK(XhciDeviceGet(controller, &transfer.Address) == NULL);
        CHECK(__DeviceGetByUsbAddress(controller, device->UsbAddress) == NULL);
        CHECK(HCIDeviceDetach(&controller->Base, &transfer.Address, NULL) == OS_ENOENT);
        CHECK(XhciEndpointGetForTransfer(controller, &transfer) == NULL);
        CHECK(XhciEndpointGet(controller, &transfer.Address) == NULL);
        controller->Base.State.Phase = USB_CONTROLLER_READY;
        CHECK(HCIConfigureHub(&controller->Base, device->UsbAddress, 4, 0) == OS_ENOENT);
        controller->Base.State.Phase = 0;

        // The device was behind a hub, which is detached now. The record that
        // stays must not point at the freed record of the hub. A device behind
        // another hub keeps its pointer.
        hub = calloc(1, sizeof(XhciDevice_t));
        other = calloc(1, sizeof(XhciDevice_t));
        CHECK(hub != NULL && other != NULL);
        hub->PortAddress = hubAddress.PortAddress;
        hub->UsbAddress = hubAddress.DeviceAddress;
        hub->State = XHCI_DEVICE_ADDRESSED;
        other->PortAddress = 8;
        other->UsbAddress = 10;
        other->Parent = device;
        ELEMENT_INIT(&hub->Header, 0, hub);
        ELEMENT_INIT(&other->Header, 0, other);
        list_append(&controller->Devices, &other->Header);
        list_append(&controller->Devices, &hub->Header);
        device->Parent = hub;
        CHECK(HCIDeviceDetach(&controller->Base, &hubAddress, NULL) == OS_EOK);
        CHECK(XhciDeviceGet(controller, &hubAddress) == NULL && device->Parent == NULL && other->Parent == device);
        list_remove(&controller->Devices, &other->Header);
        free(other);

        if (timeouts) {
            // The controller may still write to the buffer of the transfer
            // on the hardware, so it is kept until the controller stops.
            CHECK(transfer.Dma.HardwareActive && transfer.Dma.DeviceOwned);
            CHECK(endpoint->Pending.head != NULL && g_notifications == notifications);
            __ControllerFailed(controller, "the test gives the controller up");
            CHECK(g_testErrorLines == 2);
        }
        CHECK(endpoint->Pending.head == NULL && !transfer.Dma.HardwareActive && !transfer.Dma.DeviceOwned);
        CHECK(g_notifications == notifications + 1 && g_lastResult == USBTRANSFERCODE_CANCELLED && g_destroyed == 1);

        CHECK(XhciEndpointDestroyAll(controller) == OS_EOK && XhciDeviceDestroyAll(controller) == OS_EOK);
        CHECK(controller->Devices.head == NULL && controller->Slots[1] == NULL);
        g_volatileWriteModel = NULL;
        CHECK(XhciRingDestroy(&controller->CommandRing) == OS_EOK);
        CHECK(g_maps == 0 && g_bounceBuffers == 0);
    }
    puts("xHCI detach: Disable Slot tried 3 times then given up with one line, slot and memory kept until "
         "teardown passed");
}

// Disable Slot succeeds, but freeing a context of the device fails, so the
// device stays in the list as RELEASE_PENDING. The detach has answered OS_EOK
// by then, and usbd gives the USB address to a new hub. The lookups by USB
// address must not take the old record for the new hub, also when the old one
// comes first in the list.
static void
__TestReleasePendingAddress(void)
{
    struct __RecoveryFixture fixture;
    UsbManagerTransfer_t     transfer;
    UsbManagerTransfer_t     behind = { 0 };
    XhciController_t*        controller = &g_cancelController;
    XhciDevice_t*            device;
    XhciDevice_t*            child = NULL;
    XhciDevice_t             hub = { 0 };
    XhciEndpoint_t           endpoint = { .DeviceContextIndex = 1 };
    reg64_t                  dcbaa[2] = { 0 };

    __InitializeRecovery(&fixture, &transfer, false);
    device = __RecoveryDeviceOnHeap(&fixture, &transfer, dcbaa);
    device->UsbAddress = 5;
    transfer.Address.DeviceAddress = 5;
    CHECK(__DeviceGetByUsbAddress(controller, 5) == device);
    CHECK(HCIDeviceDetach(&controller->Base, &transfer.Address, NULL) == OS_EOK);

    // The slot is still on, so the device keeps its address.
    CHECK(device->State == XHCI_DEVICE_DETACHING && __DeviceGetByUsbAddress(controller, 5) == device);
    g_failBufferFree = device->DeviceContextDMA;
    __CompleteRecoveryCommand(XHCI_TRB_COMPLETION_SUCCESS);
    CHECK(device->State == XHCI_DEVICE_RELEASE_PENDING && controller->Devices.head == &device->Header);
    CHECK(__DeviceGetByUsbAddress(controller, 5) == NULL);

    // No hub has the address yet. A hub request finds nothing, and a device
    // behind the address is refused without a record.
    controller->Base.State.Phase = USB_CONTROLLER_READY;
    CHECK(HCIConfigureHub(&controller->Base, 5, 4, 0) == OS_ENOENT);
    behind.Address = (USBAddress_t) { .HubAddress = 5, .PortAddress = 1 };
    CHECK(XhciDeviceEnsure(controller, &behind, &endpoint, &child) == OS_EINVALPARAMS);
    CHECK(child == NULL && controller->Devices.count == 1);

    // The new hub has the address. Both lookups find it behind the old record.
    // It has no address command yet, so the hub request answers OS_EBUSY, which
    // tells it from a device that is not there.
    hub.UsbAddress = 5;
    hub.State = XHCI_DEVICE_ADDRESS_PENDING;
    ELEMENT_INIT(&hub.Header, 0, &hub);
    list_append(&controller->Devices, &hub.Header);
    CHECK(__DeviceGetByUsbAddress(controller, 5) == &hub);
    CHECK(HCIConfigureHub(&controller->Base, 5, 4, 0) == OS_EBUSY);
    list_remove(&controller->Devices, &hub.Header);
    controller->Base.State.Phase = 0;

    // The memory can be freed again, and the old record goes.
    g_failBufferFree = NULL;
    __Tick(1);
    CHECK(controller->Devices.head == NULL && !controller->RecoveryPending);
    CHECK(XhciRingDestroy(&controller->CommandRing) == OS_EOK);
    CHECK(g_maps == 0 && g_bounceBuffers == 0);
    puts("xHCI detach: a device whose slot is off is not found by its USB address passed");
}

// Hands the queued command completions to the driver without a pass of the
// manager, so transfers that the driver returned stay on the work queue.
static void
__ModelComplete(void)
{
    for (int i = 0; i < g_model.EventCount; i++) {
        XhciTrb_t event = g_model.Events[i];
        XhciCommandHandleCompletion(&g_cancelController, &event);
    }
    g_model.EventCount = 0;
}

// The driver finds a device by hub, port and USB address. Only a control
// request to endpoint 0 at address 0 creates a device, and only on a port
// that has none in use. Everything else is refused with OS_ENOENT and leaves
// no record behind.
static void
__TestDeviceAddresses(void)
{
    static const struct {
        enum USBTransferType Type;
        uint8_t              Device;
        uint8_t              Endpoint;
    } refused[] = {
        { USBTRANSFER_TYPE_BULK, 5, 1 },
        { USBTRANSFER_TYPE_CONTROL, 5, 0 },
        { USBTRANSFER_TYPE_INTERRUPT, 0, 1 },
        { USBTRANSFER_TYPE_CONTROL, 0, 1 },
        { USBTRANSFER_TYPE_BULK, 0, 0 }
    };
    XhciController_t*    controller = &g_cancelController;
    USBAddress_t         none = { .PortAddress = 3 };
    USBAddress_t         five = { .PortAddress = 3, .DeviceAddress = 5 };
    UsbManagerTransfer_t transfer;
    UsbManagerTransfer_t setAddress;
    UsbManagerTransfer_t second;
    UsbManagerTransfer_t late = { .DeviceID = 77 };
    XhciDevice_t*        device;
    XhciDevice_t*        newDevice;

    __ModelSetup();
    controller->Ports = g_modelPorts;
    controller->Base.PortCount = 8;
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        late.Type = refused[i].Type;
        late.Address = none;
        late.Address.DeviceAddress = refused[i].Device;
        late.Address.EndpointAddress = refused[i].Endpoint;
        CHECK(HCITransferQueue(&late) == OS_ENOENT);
        CHECK(controller->Devices.head == NULL && controller->XhciEndpoints.head == NULL);
    }
    CHECK(HCIEndpointReset(&controller->Base, &five) == OS_ENOENT);
    CHECK(HCIDeviceDetach(&controller->Base, &five, NULL) == OS_ENOENT);
    CHECK(controller->CommandRing.Used == 0);

    // The device has address 0 until its Address Device has completed, so a
    // repeated SET_ADDRESS still finds it.
    device = __ModelEnsureDevice(&transfer);
    __ModelDeliver();
    CHECK(device->State == XHCI_DEVICE_DEFAULT);
    setAddress = transfer;
    setAddress.ElementCount = 2;
    setAddress.Dma.Setup = (usb_packet_t) {
        .Direction = USBPACKET_DIRECTION_OUT, .Type = USBPACKET_TYPE_SET_ADDRESS, .ValueLo = 5
    };
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    CHECK(XhciDeviceSetAddress(controller, device, &setAddress) == OS_EINCOMPLETE);
    CHECK(XhciDeviceGet(controller, &none) == device && XhciDeviceGet(controller, &five) == NULL);
    g_model.Hang = -1;
    __ModelRun();
    __ModelComplete();
    UsbManagerForgetTransferWork(&setAddress);
    CHECK(device->State == XHCI_DEVICE_ADDRESSED && device->UsbAddress == 5);
    CHECK(XhciDeviceGet(controller, &none) == NULL && XhciDeviceGet(controller, &five) == device);
    CHECK(XhciEndpointGet(controller, &five) == device->DefaultEndpoint);
    CHECK(XhciEndpointGet(controller, &none) == NULL);
    five.HubAddress = 1;
    CHECK(XhciDeviceGet(controller, &five) == NULL);
    five.HubAddress = 0;

    // The answer to SET_ADDRESS was lost and usbd repeats it. No second
    // device is made on the port. The detach with address 0 that follows
    // means the device that is there.
    late = transfer;
    late.DeviceID = 77;
    late.State = USBTRANSFER_STATE_CREATED;
    CHECK(HCITransferQueue(&late) == OS_ENOENT && controller->Devices.count == 1);
    g_modelPorts[3].StatusControl = 0;
    g_model.Hang = controller->CommandRing.EnqueueIndex;
    CHECK(HCIDeviceDetach(&controller->Base, &none, NULL) == OS_EOK);
    CHECK(device->State == XHCI_DEVICE_DETACHING);

    // The detach still runs. A late request to the old device is refused and
    // sets no endpoint up, and the next device on the port gets a record of
    // its own.
    late.Address = five;
    CHECK(HCITransferQueue(&late) == OS_ENOENT);
    late.Type = USBTRANSFER_TYPE_BULK;
    late.Address.EndpointAddress = 1;
    CHECK(HCITransferQueue(&late) == OS_ENOENT && controller->XhciEndpoints.count == 1);
    CHECK(HCIEndpointReset(&controller->Base, &five) == OS_ENOENT);
    second = transfer;
    second.DeviceID = 77;
    CHECK(HCITransferQueue(&second) == OS_EOK && controller->Devices.count == 2);
    newDevice = XhciDeviceGet(controller, &none);
    CHECK(newDevice != NULL && newDevice != device && newDevice->DefaultEndpoint != device->DefaultEndpoint);
    CHECK(HCIDeviceDetach(&controller->Base, &none, NULL) == OS_EOK);
    CHECK(newDevice->State == XHCI_DEVICE_DETACHING);
    UsbManagerForgetTransferWork(&second);
    g_model.Hang = -1;
    __ModelRun();
    __ModelDeliver();
    CHECK(controller->Devices.head == NULL && controller->XhciEndpoints.head == NULL);
    CHECK(g_testErrorLines == 0 && g_testWarningLines == 0);
    __ModelTeardown();
    puts("xHCI devices: found by hub, port and USB address, created only by the first request at address 0, "
         "late requests refused passed");
}

// The slot of a pulled device is off, but the ring of its endpoint cannot be
// freed, so both records stay in front of their lists. The next device on the port gets the same
// hub, port and USB address. No request may reach the old record any more. The
// address is 0 when the old device was pulled before it got one.
static void
__TestReleasePendingDevice(void)
{
    static const uint8_t addresses[] = { 0, 5 };
    XhciController_t*    controller = &g_cancelController;
    USBAddress_t         none = { .PortAddress = 3 };
    USBAddress_t         address = { .PortAddress = 3 };
    UsbManagerTransfer_t transfer;
    UsbManagerTransfer_t late;
    UsbManagerTransfer_t first;
    XhciDevice_t*        device;
    XhciDevice_t*        newDevice;
    XhciEndpoint_t*      oldEndpoint;
    uint32_t             slotLimit;

    for (size_t i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
        __ModelSetup();
        device = __ModelEnsureDevice(&transfer);
        __ModelDeliver();
        CHECK(device->State == XHCI_DEVICE_DEFAULT);
        device->UsbAddress = addresses[i];
        address.DeviceAddress = addresses[i];
        oldEndpoint = device->DefaultEndpoint;

        // The endpoint stays as well, and it still names the old record.
        g_modelPorts[3].StatusControl = 0;
        g_failBufferFree = oldEndpoint->TransferRing.BufferHandle;
        CHECK(HCIDeviceDetach(&controller->Base, &address, NULL) == OS_EOK);
        __ModelDeliver();
        CHECK(device->State == XHCI_DEVICE_RELEASE_PENDING && controller->RecoveryPending);
        CHECK(controller->Slots[MODEL_SLOT] == NULL && controller->XhciEndpoints.count == 1);

        // Nothing is found, and a second detach changes nothing.
        CHECK(XhciDeviceGet(controller, &address) == NULL && XhciEndpointGet(controller, &address) == NULL);
        CHECK(HCIPipeSlotLimit(&controller->Base, &address, &slotLimit) == OS_ENOENT);
        CHECK(HCIEndpointReset(&controller->Base, &address) == OS_ENOENT);
        CHECK(HCIDeviceDetach(&controller->Base, &address, NULL) == OS_ENOENT);
        CHECK(controller->CommandRing.Used == 0 && controller->RecoveryPending);

        // A late request to the old address makes no record.
        late = transfer;
        late.DeviceID = 77;
        late.Address.DeviceAddress = 5;
        CHECK(HCITransferQueue(&late) == OS_ENOENT);
        CHECK(controller->Devices.count == 1 && controller->XhciEndpoints.count == 1);

        // The first request at address 0 is for the new device. It gets a
        // record and an endpoint of its own behind the old ones.
        g_modelPorts[3].StatusControl = XHCI_PORT_STATUS_CONNECTED | XHCI_PORT_STATUS_ENABLED;
        first = transfer;
        first.DeviceID = 77;
        first.State = USBTRANSFER_STATE_CREATED;
        CHECK(HCITransferQueue(&first) == OS_EOK && controller->Devices.count == 2);
        newDevice = XhciDeviceGet(controller, &none);
        CHECK(newDevice != NULL && newDevice != device && controller->Devices.head == &device->Header);
        CHECK(newDevice->DefaultEndpoint != oldEndpoint && oldEndpoint->Device == device);
        __ModelDeliver();
        CHECK(newDevice->State == XHCI_DEVICE_DEFAULT && newDevice->SlotId == MODEL_SLOT);
        UsbManagerForgetTransferWork(&first);
        newDevice->UsbAddress = addresses[i];
        CHECK(XhciDeviceGet(controller, &address) == newDevice);
        CHECK(XhciEndpointGet(controller, &address) == newDevice->DefaultEndpoint);
        CHECK(HCIPipeSlotLimit(&controller->Base, &address, &slotLimit) == OS_EOK);

        // The detach takes the new device. Its Disable Slot does not complete
        // yet, and the old record is left alone.
        g_modelPorts[3].StatusControl = 0;
        g_model.Hang = controller->CommandRing.EnqueueIndex;
        CHECK(HCIDeviceDetach(&controller->Base, &address, NULL) == OS_EOK);
        CHECK(newDevice->State == XHCI_DEVICE_DETACHING && device->State == XHCI_DEVICE_RELEASE_PENDING);
        CHECK(controller->CommandRing.Used == 1 && controller->Slots[MODEL_SLOT] == newDevice);

        // The memory can be freed again. The old record goes, the new one stays.
        g_failBufferFree = NULL;
        __Tick(1);
        CHECK(controller->Devices.count == 1 && controller->Devices.head == &newDevice->Header);
        CHECK(controller->XhciEndpoints.count == 1 && controller->Slots[MODEL_SLOT] == newDevice);
        CHECK(!controller->RecoveryPending && XhciDeviceGet(controller, &address) == newDevice);

        g_model.Hang = -1;
        __ModelRun();
        __ModelDeliver();
        CHECK(controller->Devices.head == NULL && controller->XhciEndpoints.head == NULL);
        CHECK(g_testErrorLines == 0 && g_testWarningLines == 0);
        __ModelTeardown();
        CHECK(g_maps == 0 && g_bounceBuffers == 0);
    }
    puts("xHCI detach: a device whose slot is off is not in the way of the next one on its port passed");
}

static void
__TestCommandsAndResets(void)
{
    __TestDeviceAddresses();
    __TestCommandTimeoutEachType();
    __TestCommandTimeoutFromCurrent();
    __TestCommandAbortVariants();
    __TestCommandAbortFails();
    __TestCommandRingStoppedPointers();
    __TestSkippedAbortedCommand();
    __TestCommandRingStoppedAtLink();
    __TestLateEnableSlot();
    __TestBulkResetRecovery();
    __TestEndpointResetRefused();
    __TestToggleResetStopTimeout();
    __TestControllerFailedPendingTransfers();
    __TestResetInputContextBusy();
    __TestConfigureEndpointsInTurn();
    __TestDetachWithoutSlot();
    __TestDetachDuringToggleReset();
    __TestDetachDuringEnableSlot();
    __TestDetachDuringAddressDevice();
    __TestDisableSlotNotEnabled();
    __TestDisableSlotGivenUp();
    __TestReleasePendingAddress();
    __TestReleasePendingDevice();
}
