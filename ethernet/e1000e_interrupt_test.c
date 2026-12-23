// Tests of the interrupt of the e1000e driver: the fast handler, each step of the
// setup with its cleanup and the fallback to polling, wake-ups of the module
// loop, causes that pile up, link changes, lost frames, the stop, and teardown at
// every state of the interrupt. Runs as part of e1000e_test.c, against the model
// in e1000e_model.c.

#include "e1000e_model.h"

#define RX_DONE 0x03

static const uint8_t g_broadcast[] = { 255, 255, 255, 255, 255, 255 };

static E1000eController_t g_controller;
static BusDevice_t        g_device;

static void
Wait(uint64_t milliseconds)
{
    g_time += milliseconds * 1000;
}

static struct Card*
Create(void)
{
    struct Card* card = &g_cards[0];

    ResetModel();
    CHECK(CreateWith(&g_controller, &g_device, card) == OS_EOK);
    ModelSettle(&g_controller);
    CHECK(E1000eControllerProcess(&g_controller) ==
        (card->Delivering ? E1000E_MAINTENANCE_INTERVAL_MS : E1000E_POLL_INTERVAL_MS));
    CHECK(card->Common->Link.Carrier == 1);
    return card;
}

// A running controller. The causes that the start left are handled.
static struct Card*
CreateRunning(void)
{
    struct Card* card = Create();

    CHECK(Prepare(&g_controller) == OS_EOK);
    CHECK(*Reg(card, IMS) == 0);
    CHECK(Start(&g_controller) == OS_EOK);
    CHECK(*Reg(card, IMS) == (card->Delivering ? ALL_CAUSES : 0));
    CHECK(g_events[0].Raised == false && card->HandlerRuns == 0);
    ModelSettle(&g_controller);
    return card;
}

// Handle the wake-up of the handler like OnEvent does. No time passes.
static void
WakeUp(struct Card* card)
{
    CHECK(g_events[card->Descriptor - EVENT_DESCRIPTOR].Raised);
    E1000eControllerProcessInterrupt(&g_controller);
}

static bool
Raised(const struct Card* card)
{
    return g_events[card->Descriptor - EVENT_DESCRIPTOR].Raised;
}

static EthernetSlot_t*
PostReceive(void)
{
    EthernetSlot_t* slot = NewSlot(true, 2048);

    CHECK(Submit(&g_controller, slot) == OS_EOK);
    return slot;
}

static void
Arrive(struct Card* card)
{
    uint8_t frame[60];

    MakeFrame(frame, g_broadcast, sizeof(frame), 1);
    CHECK(ModelReceive(card, frame, sizeof(frame), RX_DONE, 0));
}

static void
TestHandler(void)
{
    E1000eInterruptShared_t* shared = &g_controller.Interrupt.Shared;
    struct Card*             card;

    // INTx: read the causes, switch them off, and read back so the write has
    // arrived. The causes are kept for the service and the event is raised.
    g_offeredModes = INTERRUPT_STRATEGY_INTx;
    card = CreateRunning();
    CHECK(shared->Mode == INTERRUPT_STRATEGY_INTx && Logged("using an INTx interrupt"));
    ModelCause(card, RXT0 | TXDW);
    CHECK(card->HandlerRuns == 1 && !strcmp(card->HandlerLog, "rC0 wD8 r8 "));
    CHECK(*Reg(card, IMS) == 0 && *Reg(card, ICR) == 0 && Raised(card));
    CHECK(atomic_load(&shared->Causes) == (ASSERTED | RXT0 | TXDW) && atomic_load(&shared->Failures) == 0);

    // The line is shared. Without INT_ASSERTED the interrupt is not ours, and
    // nothing is written, recorded or signaled.
    CHECK(ModelRunHandler(card) == IRQSTATUS_NOT_HANDLED && !strcmp(card->HandlerLog, "rC0 "));
    WakeUp(card);
    CHECK(atomic_load(&shared->Causes) == 0 && *Reg(card, IMS) == ALL_CAUSES && !Raised(card));
    CHECK(ModelRunHandler(card) == IRQSTATUS_NOT_HANDLED);
    CHECK(*Reg(card, IMS) == ALL_CAUSES && atomic_load(&shared->Causes) == 0 && !Raised(card));

    // A card that is gone leaves the line to the other devices.
    card->Gone = true;
    CHECK(ModelRunHandler(card) == IRQSTATUS_NOT_HANDLED && !strcmp(card->HandlerLog, "rC0 "));
    CHECK(atomic_load(&shared->Causes) == 0 && !Raised(card));
    card->Gone = false;
    DestroyAndCheck(&g_controller, card);

    // MSI: the message is always ours, and nothing is read back. The causes stay
    // off afterwards, also when ICR was empty, so INT_ASSERTED must be recorded.
    g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;
    card = CreateRunning();
    CHECK(shared->Mode == INTERRUPT_STRATEGY_MSI && Logged("using an MSI interrupt"));
    ModelCause(card, RXT0);
    CHECK(card->HandlerRuns == 1 && !strcmp(card->HandlerLog, "rC0 wD8 "));
    CHECK(atomic_load(&shared->Causes) == (ASSERTED | RXT0));
    WakeUp(card);
    CHECK(ModelRunHandler(card) == IRQSTATUS_HANDLED);
    CHECK(*Reg(card, IMS) == 0 && atomic_load(&shared->Causes) == ASSERTED && Raised(card));

    // Causes of several handler runs add up. The event is raised already, which is
    // no failure.
    *Reg(card, ICR) = LSC;
    CHECK(ModelRunHandler(card) == IRQSTATUS_HANDLED);
    *Reg(card, ICR) = TXDW;
    CHECK(ModelRunHandler(card) == IRQSTATUS_HANDLED);
    CHECK(atomic_load(&shared->Causes) == (ASSERTED | LSC | TXDW) && atomic_load(&shared->Failures) == 0);
    WakeUp(card);
    CHECK(*Reg(card, IMS) == ALL_CAUSES && !Raised(card));

    // The handler counts what fails, and the service reports it once.
    g_handlerWriteFails = g_signalFails = true;
    CHECK(ModelRunHandler(card) == IRQSTATUS_HANDLED && atomic_load(&shared->Failures) == 2);
    CHECK(!Raised(card));
    g_handlerWriteFails = g_signalFails = false;
    ClearLog();
    E1000eControllerProcess(&g_controller);
    CHECK(g_errors == 1 && Logged("2 register writes or event signals failed"));
    CHECK(atomic_load(&shared->Failures) == 0 && *Reg(card, IMS) == ALL_CAUSES);
    ClearLog();
    E1000eControllerProcess(&g_controller);
    CHECK(g_log[0] == 0);
    DestroyAndCheck(&g_controller, card);
}

// A frame in each direction completes at the wake-up, without time passing.
static void
CheckSingleFrames(struct Card* card)
{
    EthernetSlot_t* transmit = NewSlot(false, 60);
    EthernetSlot_t* receive = PostReceive();
    uint64_t        start = g_time;

    CHECK(Submit(&g_controller, transmit) == OS_EOK && transmit->Completions == 0);
    WakeUp(card);
    CHECK(transmit->Completions == 1 && transmit->Status == OS_EOK && !Raised(card));
    Arrive(card);
    WakeUp(card);
    CHECK(receive->Completions == 1 && receive->Status == OS_EOK && !Raised(card));
    CHECK(g_time == start && *Reg(card, IMS) == ALL_CAUSES);
}

static void
TestWakeUp(void)
{
    EthernetSlot_t* slots[6];
    struct Card*    card = CreateRunning();
    unsigned        runs;

    CheckSingleFrames(card);

    // Frames that come before the service runs cost one interrupt together.
    for (int i = 0; i < 6; i++) {
        slots[i] = PostReceive();
    }
    runs = card->HandlerRuns;
    Arrive(card);
    Arrive(card);
    Arrive(card);
    CHECK(card->HandlerRuns == runs + 1);
    WakeUp(card);
    CHECK(slots[2]->Completions == 1 && !slots[3]->Completions);

    // The three frames were handled, but the cause of the later two is still in
    // ICR. Enabling it wakes the service once more, which finds nothing.
    CHECK(card->HandlerRuns == runs + 2 && Raised(card));
    WakeUp(card);
    CHECK(card->HandlerRuns == runs + 2 && !Raised(card) && !slots[3]->Completions);
    CHECK(*Reg(card, IMS) == ALL_CAUSES && card->Common->Faults == 0);
    DestroyAndCheck(&g_controller, card);
}

static void
ArriveAfterPoll(void)
{
    // The causes must still be off here, or every frame would interrupt.
    CHECK(*Reg(&g_cards[0], IMS) == 0);
    Arrive(&g_cards[0]);
}

static void
TestLateFrame(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[2];

    // A frame that arrives between the emptied rings and the enabled causes
    // gets its own wake-up at once.
    slots[0] = PostReceive();
    slots[1] = PostReceive();
    Arrive(card);
    g_afterPoll = ArriveAfterPoll;
    WakeUp(card);
    CHECK(slots[0]->Completions == 1 && !slots[1]->Completions && Raised(card));
    WakeUp(card);
    CHECK(slots[1]->Completions == 1 && !Raised(card));

    // The signal gets lost. The regular pass finds the frame 100 ms later and
    // switches the causes on again.
    slots[0] = PostReceive();
    g_signalFails = true;
    Arrive(card);
    g_signalFails = false;
    CHECK(!Raised(card) && *Reg(card, IMS) == 0);
    Wait(E1000E_MAINTENANCE_INTERVAL_MS);
    CHECK(E1000eControllerProcess(&g_controller) == E1000E_MAINTENANCE_INTERVAL_MS);
    CHECK(slots[0]->Completions == 1 && *Reg(card, IMS) == ALL_CAUSES);

    // The regular pass is faster than the wake-up. The event still finds its way
    // back to zero and changes nothing.
    slots[0] = PostReceive();
    Arrive(card);
    E1000eControllerProcess(&g_controller);
    CHECK(slots[0]->Completions == 1 && *Reg(card, IMS) == ALL_CAUSES && Raised(card));
    card->Writes = card->Reads = 0;
    WakeUp(card);
    CHECK(card->Writes == 0 && card->Reads == 0 && !Raised(card));

    // The causes cannot be switched on again. The session faults.
    slots[0] = PostReceive();
    Arrive(card);
    g_failWrite = g_writes + 1;
    WakeUp(card);
    CHECK(g_failedOffset == IMS && slots[0]->Completions == 1);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_EDEVFAULT);
    DestroyAndCheck(&g_controller, card);
}

static void
TestEventFailures(void)
{
    struct Card* card = CreateRunning();

    // An event that is not raised is not read.
    E1000eInterruptResetEvent(&g_controller);
    CHECK(g_events[0].Reads == 0 && g_warnings == 0);

    // A failed query or read is logged, and the causes are handled anyway.
    ModelCause(card, RXT0);
    g_eventQueryFails = true;
    WakeUp(card);
    CHECK(g_events[0].Reads == 0 && g_warnings == 1 && *Reg(card, IMS) == ALL_CAUSES);
    g_eventQueryFails = false;
    g_eventReadFails = true;
    WakeUp(card);
    CHECK(g_events[0].Reads == 1 && g_warnings == 2);
    g_eventReadFails = false;
    WakeUp(card);
    CHECK(!Raised(card) && g_warnings == 2);

    // A failed removal or close at the teardown is logged and ends it anyway.
    g_loopRemoveFails = g_eventCloseFails = true;
    ClearLog();
    DestroyAndCheck(&g_controller, card);
    CHECK(g_warnings == 2 && g_errors == 0);
}

static void
TestLinkChange(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slot = NewSlot(false, 60);
    uint32_t        link = card->LinkBits;
    uint64_t        start = g_time;

    // LSC has the link read at once. The frame of the wait stays in the ring.
    ModelSetLink(card, 0);
    CHECK(card->Common->Link.Carrier == 1);
    WakeUp(card);
    CHECK(card->Common->Link.Carrier == 0 && *Reg(card, IMS) == ALL_CAUSES);
    CHECK(Submit(&g_controller, slot) == OS_EOK && !Raised(card) && card->SentCount == 0);

    // After the change the next regular read is a second away again.
    CHECK(g_controller.Link.NextPoll == start / 1000 + E1000E_LINK_POLL_INTERVAL_MS);

    // The link is back, and the card sends the frame.
    ModelSetLink(card, link);
    WakeUp(card);
    CHECK(card->Common->Link.Carrier == 1 && slot->Accepted);
    ModelTransmit(card);
    WakeUp(card);
    CHECK(slot->Completions == 1 && slot->Status == OS_EOK);
    // Only the steps of a PCH card for the new link take time.
    CHECK(ModelIsPch() || g_time == start);

    // Any other cause leaves the link alone.
    card->Reads = 0;
    ModelCause(card, COMMON_CAUSES & ~LSC);
    WakeUp(card);
    CHECK(card->Reads == 0);

    // A change without its cause is seen by the regular read.
    card->LinkBits = 0;
    CHECK(ModelIsPch() || g_controller.Link.NextPoll == g_time / 1000 + E1000E_LINK_POLL_INTERVAL_MS);
    Wait(g_controller.Link.NextPoll - g_time / 1000 - 1);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Link.Carrier == 1);
    Wait(1);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Link.Carrier == 0);
    DestroyAndCheck(&g_controller, card);
}

static void
TestLostFrames(void)
{
    struct Card* card = CreateRunning();
    unsigned*    drops = card->Common->Drops;

    // RXO is a frame the card had no room for. RXSEQ is a damaged one, and only
    // counts while the link is up.
    ModelCause(card, RXO);
    WakeUp(card);
    CHECK(drops[EthernetReceiveNoBuffer] == 1 && drops[EthernetReceiveError] == 0);
    ModelCause(card, RXSEQ);
    WakeUp(card);
    CHECK(drops[EthernetReceiveNoBuffer] == 1 && drops[EthernetReceiveError] == 1);
    ModelCause(card, RXT0 | RXDMT0 | TXDW);
    WakeUp(card);
    card->LinkBits = 0;
    ModelCause(card, LSC | RXSEQ);
    WakeUp(card);
    CHECK(drops[EthernetReceiveNoBuffer] == 1 && drops[EthernetReceiveError] == 1);
    DestroyAndCheck(&g_controller, card);
}

static void
TestStopWithInterrupt(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slot = PostReceive();
    unsigned        runs;

    // A wake-up is on its way when the queues stop. The model checks that the
    // causes are off before the reset. The late wake-up switches nothing on.
    Arrive(card);
    runs = card->HandlerRuns;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slot->Status == OS_ECANCELLED);
    CHECK(*Reg(card, IMS) == 0 && Raised(card));
    WakeUp(card);
    CHECK(*Reg(card, IMS) == 0 && card->HandlerRuns == runs && !Raised(card));

    // Causes that happen while the queues are stopped raise nothing, and the
    // pass keeps its pace.
    ModelSetLink(card, 0);
    CHECK(!Raised(card) && E1000eControllerProcess(&g_controller) == E1000E_MAINTENANCE_INTERVAL_MS);

    // The next run starts from a reset, which must enable the causes again.
    card->LinkBits = BIT(0) | BIT(1) | BIT(7);
    CHECK(Prepare(&g_controller) == OS_EOK && *Reg(card, IMS) == 0);
    CHECK(Start(&g_controller) == OS_EOK && *Reg(card, IMS) == ALL_CAUSES && *Reg(card, ITR) == 195);
    Wait(1000);
    E1000eControllerProcess(&g_controller);
    CheckSingleFrames(card);

    // The stop fails at first. A late wake-up during the teardown leaves the
    // rings alone.
    slot = PostReceive();
    Arrive(card);
    card->StuckResets = 1;
    CHECK(E1000eControllerDestroy(&g_controller) == ModelStuckStatus());
    CHECK(g_controller.State == E1000E_STATE_STOPPING);
    card->Reads = card->Writes = 0;
    WakeUp(card);
    CHECK(!Raised(card) && !slot->Completions && card->Reads == 0 && card->Writes == 0);
    DestroyAndCheck(&g_controller, card);
    CHECK(slot->Completions == 1 && slot->Status == OS_ECANCELLED);
}

static void
TestSetupFailures(void)
{
    static const char* messages[] = {
        "creating the interrupt event failed", "making the interrupt event non-blocking failed",
        "adding the interrupt event to the I/O set failed", "allocating an interrupt failed",
        "setting the interrupt event failed", "setting the interrupt handler failed",
        "giving the registers to the interrupt handler failed",
        "giving the shared memory to the interrupt handler failed", "enabling the interrupt failed"
    };
    struct Card*    card = &g_cards[0];
    EthernetSlot_t* slot;

    for (int step = FailEventCreate; step <= FailInterruptEnable; step++) {
        // Everything is released again, and the driver polls.
        ResetModel();
        g_failure = step;
        CHECK(CreateWith(&g_controller, &g_device, card) == OS_EOK);
        ModelSettle(&g_controller);
        CHECK(g_errors == 1 && g_warnings == 1 && Logged(messages[step - FailEventCreate]));
        CHECK(Logged("polling every 10 ms") && !Logged("using an"));
        CHECK(g_controller.Interrupt.State == E1000E_INTERRUPT_NONE && card->Source == NULL);
        CheckNoEvents();
        g_failure = FailNone;
        CHECK(E1000eControllerProcess(&g_controller) == E1000E_POLL_INTERVAL_MS);
        CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK && *Reg(card, IMS) == 0);
        slot = PostReceive();
        Arrive(card);
        CHECK(E1000eControllerProcess(&g_controller) == E1000E_POLL_INTERVAL_MS && slot->Completions == 1);
        DestroyAndCheck(&g_controller, card);
        CHECK(!strcmp(card->Events, "cleanup free close stop unmap"));

        // An interrupt that cannot be released again ends the creation. The
        // teardown tries the release again before anything else goes.
        if (step <= FailInterruptAllocate) {
            continue;
        }
        ResetModel();
        g_failure = step;
        g_releaseFails = 2;
        CHECK(CreateWith(&g_controller, &g_device, card) == OS_EBUSY);
        CHECK(g_controller.State == E1000E_STATE_MAPPED && card->Starts == 0 && g_events[0].Open);
        CHECK(g_controller.Interrupt.State == E1000E_INTERRUPT_EVENT_READY);
        g_failure = FailNone;
        CHECK(E1000eControllerDestroy(&g_controller) == OS_EBUSY);
        CHECK(g_controller.State == E1000E_STATE_STOPPED && card->DmaOpen && g_events[0].InLoop);
        DestroyAndCheck(&g_controller, card);
        CheckNoEvents();
    }
}

static void
TestPolling(void)
{
    struct Card*    card;
    EthernetSlot_t* slot;

    // Without an interrupt the pass reads the causes from the card, so a link
    // change and a lost frame are seen by the next pass.
    g_offeredModes = 0;
    card = CreateRunning();
    ModelSetLink(card, 0);
    ModelCause(card, RXO);
    CHECK(E1000eControllerProcess(&g_controller) == E1000E_POLL_INTERVAL_MS);
    CHECK(card->Common->Link.Carrier == 0 && card->Common->Drops[EthernetReceiveNoBuffer] == 1);
    CHECK(*Reg(card, ICR) == 0 && *Reg(card, IMS) == 0 && card->HandlerRuns == 0);

    // The card can set INT_ASSERTED although every cause is off, as QEMU does.
    // It must not look as if a handler had run.
    *Reg(card, ICR) = ASSERTED | RXT0;
    CHECK(E1000eInterruptTakeCauses(&g_controller) == RXT0);

    // A quiet pass costs one register read. Stopped queues cost none.
    card->Reads = card->Writes = 0;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Reads == 1 && card->Writes == 0);
    slot = PostReceive();
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slot->Completions == 1);
    if (ModelIsPch()) {
        // The reset included the PHY, so the first pass reads the link.
        E1000eControllerProcess(&g_controller);
    }
    card->Reads = 0;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Reads == 0);
    DestroyAndCheck(&g_controller, card);

    // The poll worker keeps the shorter pace.
    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    Register(&g_cards[0]);
    Run(1);
    CHECK(g_periodCount == 1 && g_periods[0] == E1000E_POLL_INTERVAL_MS * 1000);
    OnUnload();
    g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;
}

static void
TestInterruptTeardown(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slot = PostReceive();

    // The interrupt goes first, right after the card has stopped. While its
    // release fails, everything the handler can reach stays.
    g_releaseFails = 1;
    CHECK(E1000eControllerDestroy(&g_controller) == OS_EBUSY);
    CHECK(g_controller.State == E1000E_STATE_STOPPED && !strcmp(card->Events, ""));
    CHECK(g_controller.Interrupt.State == E1000E_INTERRUPT_ENABLED && g_events[0].Open && g_events[0].InLoop);
    CHECK(slot->Completions == 1 && *Reg(card, IMS) == 0 && Logged("releasing the interrupt failed"));
    DestroyAndCheck(&g_controller, card);
    CHECK(!strcmp(card->Events, "interrupt cleanup free close stop unmap"));
    CheckNoEvents();

    // The number of the closed descriptor can belong to something else now.
    CHECK(!E1000eInterruptIsEvent(&g_controller, EVENT_DESCRIPTOR));
}

// Two cards in the module. Each event reaches its own controller.
static void
TestTwoInterrupts(void)
{
    struct ioset_event  event = { .events = IOSETSYN };
    E1000eController_t* controllers[2];
    EthernetSlot_t*     slots[2];

    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    for (int i = 0; i < 2; i++) {
        Register(&g_cards[i]);
        controllers[i] = EthernetFindDevice(g_cards[i].Id)->Controller;
    }
    Run(1);
    for (int i = 0; i < 2; i++) {
        CHECK(Prepare(controllers[i]) == OS_EOK && Start(controllers[i]) == OS_EOK);
        slots[i] = NewSlot(false, 60);
        CHECK(Submit(controllers[i], slots[i]) == OS_EOK);
    }
    CHECK(g_cards[0].Descriptor != g_cards[1].Descriptor);
    CHECK(ModelWakeUp(&g_cards[1]) && slots[1]->Completions == 1 && !slots[0]->Completions);
    CHECK(ModelWakeUp(&g_cards[0]) && slots[0]->Completions == 1);
    CHECK(!ModelWakeUp(&g_cards[0]) && !ModelWakeUp(&g_cards[1]));

    // Events of other descriptors belong to the gracht server. So does an event
    // of a controller that is gone.
    event.data.iod = 5;
    CHECK(OnEvent(&event) == OS_ENOENT && OnEvent(NULL) == OS_ENOENT);
    event.data.iod = g_cards[0].Descriptor;
    event.events = 0;
    CHECK(OnEvent(&event) == OS_ENOENT);
    event.events = IOSETSYN;
    OnUnload();
    CheckNoEvents();
    CHECK(OnEvent(&event) == OS_ENOENT && !g_locked);
}

void
TestInterrupts(void)
{
    TestHandler();
    TestWakeUp();
    TestLateFrame();
    TestEventFailures();
    TestLinkChange();
    TestLostFrames();
    TestStopWithInterrupt();
    TestSetupFailures();
    TestPolling();
    TestInterruptTeardown();
    TestTwoInterrupts();
}

void
TestInterruptModes(void)
{
    struct Card* card = CreateRunning();

    // The model offers MSI and INTx, and checks that the driver asks for the
    // modes of its build.
    if (E1000E_INTERRUPT_MODES == 0) {
        CHECK(g_controller.Interrupt.State == E1000E_INTERRUPT_NONE && g_errors == 0 && g_warnings == 0);
        CHECK(Logged("interrupts are left out of this build, polling every 10 ms"));
    } else if (E1000E_INTERRUPT_MODES == INTERRUPT_STRATEGY_INTx) {
        CHECK(card->Mode == INTERRUPT_STRATEGY_INTx && Logged("using an INTx interrupt"));
    } else {
        CHECK(card->Mode == INTERRUPT_STRATEGY_MSI);
    }

#ifdef VALI_ETHERNET_DIAGNOSTICS
    // The first eight interrupts are logged, and a summary every 5 seconds.
    for (int i = 0; i < 9; i++) {
        ModelCause(card, RXT0);
        WakeUp(card);
    }
    CHECK(Logged("e1000e 7: interrupt 8, causes=0x80000080") && !Logged("interrupt 9,"));
    ClearLog();
    g_controller.Diagnostics.NextSummary = g_time / 1000 + E1000E_SUMMARY_INTERVAL_MS;
    Wait(E1000E_SUMMARY_INTERVAL_MS - 1);
    E1000eControllerProcess(&g_controller);
    CHECK(g_log[0] == 0);
    Wait(1);
    E1000eControllerProcess(&g_controller);
    CHECK(Logged("link up, TX producer=0 consumer=0 TDH=0 TDT=0") && Logged(" 9 interrupts"));
#endif
    DestroyAndCheck(&g_controller, card);
}
