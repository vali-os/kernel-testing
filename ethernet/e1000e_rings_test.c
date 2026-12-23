// Tests of the rings of the e1000e driver: prepare, start and stop, frames sent
// from and received into packet slots, dropped frames, the stall check, the link
// going down, a card that disappears, and teardown at every state. Runs as part
// of e1000e_test.c, against the model in e1000e_model.c, once with an MSI, once
// with an INTx interrupt and once by polling.

#include "e1000e_model.h"

#define ERROR_CRC 0x01
#define RX_DONE   0x03
#define RX_PART   0x01

static const uint8_t g_broadcast[] = { 255, 255, 255, 255, 255, 255 };

static E1000eController_t g_controller;
static BusDevice_t        g_device;

// Time between two passes of the poll worker, and the text that teardown events
// start with.
static uint32_t
PassInterval(void)
{
    return g_offeredModes ? E1000E_MAINTENANCE_INTERVAL_MS : E1000E_POLL_INTERVAL_MS;
}

static bool
TornDown(const struct Card* card, const char* events)
{
    char expected[128];

    snprintf(expected, sizeof(expected), "%s%s", g_offeredModes ? "interrupt " : "", events);
    return !strcmp(card->Events, expected);
}

// Create a controller on the first card and read its link, which is up. A
// missing interrupt is logged twice: the failed step, and that it polls.
static struct Card*
Create(void)
{
    struct Card* card = &g_cards[0];

    ResetModel();
    CHECK(CreateWith(&g_controller, &g_device, card) == OS_EOK);
    CHECK((g_controller.Interrupt.State == E1000E_INTERRUPT_ENABLED) == (g_offeredModes != 0));
    ModelSettle(&g_controller);
    if (g_offeredModes == 0) {
        CHECK(g_errors == 1 && g_warnings == 1 && Logged("polling every 10 ms"));
        ClearLog();
    }
    CHECK(E1000eControllerProcess(&g_controller) == PassInterval());
    CHECK(card->Common->Link.Carrier == 1);
    return card;
}

static struct Card*
CreateRunning(void)
{
    struct Card* card = Create();

    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CHECK(g_errors == 0 && g_warnings == 0);
    ModelSettle(&g_controller);
    return card;
}

static void
TestPrepare(void)
{
    struct Card* card = Create();
    uint64_t     transmit, receive;
    unsigned     resets = card->Resets;

    // No ring memory exists before the first prepare.
    CHECK(card->Allocations == 0 && g_controller.Queues.State == E1000E_QUEUES_STOPPED);
    CHECK(Prepare(&g_controller) == OS_EOK && g_controller.Queues.State == E1000E_QUEUES_PREPARED);
    CHECK(card->Resets == resets + 1 && card->Allocations == 1);

    // Both rings are in one allocation. The registers hold device addresses.
    transmit = (uint64_t)*Reg(card, TDBAH) << 32 | *Reg(card, TDBAL);
    receive = (uint64_t)*Reg(card, RDBAH) << 32 | *Reg(card, RDBAL);
    CHECK(transmit == g_controller.Queues.Storage.Address && receive == transmit + TX_RING_BYTES);
    CHECK(*Reg(card, TDLEN) == TX_RING_BYTES && *Reg(card, RDLEN) == RING_BYTES);
    CHECK(!*Reg(card, TDH) && !*Reg(card, TDT) && !*Reg(card, RDH) && !*Reg(card, RDT));
    for (int i = 0; i < TX_RING_BYTES + RING_BYTES; i++) {
        CHECK(card->Rings[i] == 0);
    }

    // Broadcast on, CRC stripped, 2048-byte buffers, nothing else. Short frames
    // are padded, and the collision settings are 15 and 63. Both kinds of
    // checksum are checked.
    CHECK(*Reg(card, RCTL) == (BIT(15) | BIT(26)));
    CHECK(*Reg(card, TCTL) == (BIT(28) | BIT(24) | BIT(3) | 15U << 4 | 63U << 12));
    CHECK(*Reg(card, RAL0) == card->NvmLow && *Reg(card, RAH0) == (0x80000000 | (card->NvmHigh & 0xFFFF)));
    CHECK(*Reg(card, RXCSUM) == (BIT(8) | BIT(9)));
    for (int i = 0; i < (ModelIsPch() ? 32 : 128); i++) {
        CHECK(*Reg(card, MTA + i * 4) == 0);
    }

    // The reset undid the chip fixes, the link setup and the driver bit. The fixes of
    // the PCH cards are checked in e1000e_pch_test.c.
    CHECK((*Reg(card, CTRL_EXT) & BIT(28)) && (*Reg(card, CTRL) & BIT(6)));
    if (!ModelIsPch()) {
        CHECK(*Reg(card, TXDCTL) == (BIT(24) | BIT(22) | BIT(16) | BIT(3)));
        CHECK(*Reg(card, CTRL_EXT) == (BIT(28) | BIT(22) | BIT(3)) && *Reg(card, CTRL) == (BIT(6) | BIT(0)));
    }

    // Polling prepared queues touches nothing.
    card->Reads = card->Writes = 0;
    EthernetPoll(&g_controller.Adapter);
    CHECK(card->Reads == 0 && card->Writes == 0);

    CHECK(Start(&g_controller) == OS_EOK && g_controller.Queues.State == E1000E_QUEUES_RUNNING);
    CHECK((*Reg(card, RCTL) & BIT(1)) && (*Reg(card, TCTL) & BIT(1)));

    // A new run uses the same memory and starts from empty rings.
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
    memset(card->Rings, 0xFF, TX_RING_BYTES + RING_BYTES);
    CHECK(Prepare(&g_controller) == OS_EOK && card->Allocations == 1);
    for (int i = 0; i < TX_RING_BYTES + RING_BYTES; i++) {
        CHECK(card->Rings[i] == 0);
    }
    DestroyAndCheck(&g_controller, card);
    CHECK(TornDown(card, "cleanup free close stop unmap"));
}

static void
TestTransmit(void)
{
    static const uint32_t lengths[] = { 14, 59, 60, 61, 1514 };
    struct Card*          card = CreateRunning();
    EthernetSlot_t*       slot;
    uint8_t               expected[2048];
    uint32_t              sent;

    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        slot = NewSlot(false, lengths[i]);
        MakeFrame(slot->Bytes, g_broadcast, lengths[i], (unsigned)i);
        memset(expected, 0xEE, sizeof(expected));
        memcpy(expected, slot->Bytes, lengths[i]);
        sent = lengths[i] < 60 ? 60 : lengths[i];
        memset(expected + lengths[i], 0, sent - lengths[i]);

        // One tail write hands the frame over, straight from the slot.
        card->Reads = card->Writes = card->TransmitTails = 0;
        CHECK(Submit(&g_controller, slot) == OS_EOK);
        CHECK(card->Reads == 0 && card->Writes == 1 && card->TransmitTails == 1);
        CHECK(card->SentCount == i + 1 && card->SentLength[i] == sent);
        CHECK(!memcmp(card->Sent[i], expected, sent) && !memcmp(slot->Bytes, expected, 2048));

        // The poll completes it with the client's length, without touching a
        // register.
        CHECK(slot->Completions == 0);
        card->Writes = 0;
        EthernetPoll(&g_controller.Adapter);
        CHECK(slot->Completions == 1 && slot->Status == OS_EOK && slot->CompletedLength == lengths[i]);
        CHECK(card->Reads == 0 && card->Writes == 0);
    }
    DestroyAndCheck(&g_controller, card);
}

static void
TestTransmitRing(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[511];
    EthernetSlot_t* extra = NewSlot(false, 100);

    for (int i = 0; i < 511; i++) {
        slots[i] = NewSlot(false, 100);
    }

    // Three rounds, so the ring wraps at a different place each time.
    for (unsigned round = 0; round < 3; round++) {
        card->TxJam = true;
        for (int i = 0; i < 511; i++) {
            MakeFrame(slots[i]->Bytes, g_broadcast, 100, round * 511 + i);
            CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
        }

        // One descriptor stays unused. The refused slot changes nothing.
        card->Writes = 0;
        CHECK(Submit(&g_controller, extra) == OS_EBUSY && card->Writes == 0);

        // Nothing completes before the card has sent it. Then all do, in order.
        EthernetPoll(&g_controller.Adapter);
        CHECK(slots[0]->Completions == round);
        card->TxJam = false;
        ModelTransmit(card);
        CHECK(card->SentCount == (round + 1) * 511);
        for (int i = 0; i < 511; i++) {
            CHECK(!memcmp(card->Sent[(round * 511 + i) % TX_RING_COUNT], slots[i]->Bytes, 100));
        }
        EthernetPoll(&g_controller.Adapter);
        for (int i = 0; i < 511; i++) {
            CHECK(slots[i]->Completions == round + 1 && slots[i]->Status == OS_EOK);
        }
    }
    CHECK(Submit(&g_controller, extra) == OS_EOK);

    // A frame that is not sent holds back the ones behind it only, not the ones
    // before it.
    card->TxJam = true;
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    EthernetPoll(&g_controller.Adapter);
    CHECK(extra->Completions == 1 && slots[0]->Completions == 3 && slots[0]->Accepted);
    DestroyAndCheck(&g_controller, card);
    CHECK(slots[0]->Completions == 4 && slots[0]->Status == OS_ECANCELLED);
}

static void
TestReceive(void)
{
    struct Card*    card = Create();
    EthernetSlot_t* slots[128];
    uint8_t         frame[1514];
    unsigned        received = 0;

    // Slots posted before the start are not handed over yet. The start hands
    // over all of them with one tail write, after the receiver is on.
    CHECK(Prepare(&g_controller) == OS_EOK);
    card->ReceiveTails = 0;
    for (int i = 0; i < 128; i++) {
        slots[i] = NewSlot(true, 2048);
        CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
    }
    CHECK(card->ReceiveTails == 0);

    // A poll before the start does not look at the rings, even at a descriptor
    // that says it is finished.
    card->Rings[TX_RING_BYTES + 12] = RX_DONE;
    EthernetPoll(&g_controller.Adapter);
    CHECK(slots[0]->Completions == 0);
    card->Rings[TX_RING_BYTES + 12] = 0;
    CHECK(Start(&g_controller) == OS_EOK && card->ReceiveTails == 1 && *Reg(card, RDT) == 128);

    // Eight rounds of a full pool, so the ring wraps four times.
    for (unsigned round = 0; round < 8; round++) {
        for (int i = 0; i < 128; i++, received++) {
            uint32_t length = i == 0 ? 14 : i == 1 ? 1514 : 60 + i;

            MakeFrame(frame, i & 1 ? g_broadcast : g_controller.Mac, length, received);
            CHECK(ModelReceive(card, frame, length, RX_DONE, 0));
        }
        card->Reads = card->Writes = 0;
        EthernetPoll(&g_controller.Adapter);
        CHECK(card->Reads == 0 && card->Writes == 0);

        for (int i = 0; i < 128; i++) {
            uint32_t length = i == 0 ? 14 : i == 1 ? 1514 : 60 + i;

            // The frame is in its slot, in order, and nothing behind it.
            MakeFrame(frame, i & 1 ? g_broadcast : g_controller.Mac, length, received - 128 + i);
            CHECK(slots[i]->Completions == round + 1 && slots[i]->Status == OS_EOK);
            CHECK(slots[i]->CompletedLength == length && !memcmp(slots[i]->Bytes, frame, length));
            CHECK(slots[i]->Bytes[length] == 0xEE);
        }

        // A batch of one slot posted while the queues run costs one tail write.
        for (int i = 0; i < 128; i++) {
            memset(slots[i]->Bytes, 0xEE, 2048);
            card->Reads = card->Writes = card->ReceiveTails = 0;
            CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
            CHECK(card->Reads == 0 && card->Writes == 1 && card->ReceiveTails == 1);
        }
    }

    // A frame that is not finished ends the pass.
    EthernetPoll(&g_controller.Adapter);
    CHECK(slots[0]->Completions == 8 && slots[0]->Accepted);
    CHECK(card->Common->Drops[0] + card->Common->Drops[1] + card->Common->Drops[2] == 0);
    CHECK(card->Common->Faults == 0 && g_errors == 0);
    DestroyAndCheck(&g_controller, card);
    CHECK(slots[127]->Completions == 9 && slots[127]->Status == OS_ECANCELLED);
}

static void
TestReceiveDrops(void)
{
    static const uint8_t other[] = { 0x52, 0x54, 0x00, 0x01, 0x07, 0x03 };
    static const uint8_t multicast[] = { 0x01, 0x00, 0x5E, 0x00, 0x00, 0x01 };
    static const struct {
        const uint8_t*           Destination;
        uint32_t                 Length;
        uint8_t                  Errors;
        bool                     Good;
        enum EthernetReceiveDrop Reason;
    } cases[] = {
        { NULL,      13,   0,    false, EthernetReceiveError },
        { NULL,      0,    0,    false, EthernetReceiveError },
        { NULL,      14,   0,    true,  EthernetReceiveError },
        { NULL,      1514, 0,    true,  EthernetReceiveError },
        { NULL,      1515, 0,    false, EthernetReceiveError },
        { NULL,      1522, 0,    false, EthernetReceiveError },
        { NULL,      9000, 0,    false, EthernetReceiveError },
        { NULL,      60,   0x01, false, EthernetReceiveError },
        { NULL,      60,   0x02, false, EthernetReceiveError },
        { NULL,      60,   0x04, false, EthernetReceiveError },
        { NULL,      60,   0x10, false, EthernetReceiveError },
        { NULL,      60,   0x80, false, EthernetReceiveError },
        // The card's own checksum results are no reason to drop a frame.
        { NULL,      60,   0x20, true,  EthernetReceiveError },
        { NULL,      60,   0x40, true,  EthernetReceiveError },
        { other,     60,   0,    false, EthernetReceiveFiltered },
        { multicast, 60,   0,    false, EthernetReceiveFiltered }
    };
    struct Card*    card;
    EthernetSlot_t* slots[3];
    uint8_t         frame[9000];

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        card = CreateRunning();
        slots[0] = NewSlot(true, 2048);
        CHECK(Submit(&g_controller, slots[0]) == OS_EOK && *Reg(card, RDT) == 1);
        MakeFrame(frame, cases[i].Destination ? cases[i].Destination : g_controller.Mac, 9000, 1);
        CHECK(ModelReceive(card, frame, cases[i].Length, RX_DONE, cases[i].Errors));
        EthernetPoll(&g_controller.Adapter);
        if (cases[i].Good) {
            CHECK(slots[0]->Completions == 1 && slots[0]->CompletedLength == cases[i].Length);
            CHECK(card->Common->Drops[EthernetReceiveError] == 0 && *Reg(card, RDT) == 1);
        } else {
            // The slot goes back to the card, and takes the next good frame.
            CHECK(slots[0]->Completions == 0 && slots[0]->Accepted);
            for (int reason = 0; reason < 3; reason++) {
                CHECK(card->Common->Drops[reason] == (reason == (int)cases[i].Reason ? 1U : 0U));
            }
            CHECK(*Reg(card, RDT) == 2);
            MakeFrame(frame, g_controller.Mac, 60, 2);
            CHECK(ModelReceive(card, frame, 60, RX_DONE, 0));
            EthernetPoll(&g_controller.Adapter);
            CHECK(slots[0]->Completions == 1 && !memcmp(slots[0]->Bytes, frame, 60));
        }
        CHECK(card->Common->Faults == 0);
        DestroyAndCheck(&g_controller, card);
    }

    // Several drops in one pass cost one tail write, and a good frame between
    // them still completes.
    card = CreateRunning();
    for (int i = 0; i < 3; i++) {
        slots[i] = NewSlot(true, 2048);
        CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
        MakeFrame(frame, g_controller.Mac, 60, i);
        CHECK(ModelReceive(card, frame, 60, RX_DONE, i == 1 ? 0 : ERROR_CRC));
    }
    // The card had nothing left for a fourth frame. That is reported once.
    CHECK(!ModelReceive(card, frame, 60, RX_DONE, 0) && !ModelReceive(card, frame, 60, RX_DONE, 0));
    // With an interrupt the pass also switches the causes on again.
    card->Writes = card->ReceiveTails = 0;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Writes == (g_offeredModes ? 2U : 1U) && card->ReceiveTails == 1 && *Reg(card, RDT) == 5);
    CHECK(slots[1]->Completions == 1 && slots[0]->Accepted && slots[2]->Accepted);

    // The handler ran for the first frame, so with an interrupt the lost one is
    // found by the pass after this.
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Drops[EthernetReceiveError] == 2 && card->Common->Drops[EthernetReceiveNoBuffer] == 1);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Drops[EthernetReceiveNoBuffer] == 1);
    DestroyAndCheck(&g_controller, card);

    // A frame over three buffers is dropped whole, although its last part looks
    // like a good frame. The next frame is taken.
    card = CreateRunning();
    for (int i = 0; i < 3; i++) {
        slots[i] = NewSlot(true, 2048);
        CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
        MakeFrame(frame, g_controller.Mac, 60, i);
        CHECK(ModelReceive(card, frame, 60, i == 2 ? RX_DONE : RX_PART, 0));
    }
    EthernetPoll(&g_controller.Adapter);
    CHECK(!slots[0]->Completions && !slots[1]->Completions && !slots[2]->Completions);
    CHECK(card->Common->Drops[EthernetReceiveError] == 3);
    CHECK(ModelReceive(card, frame, 60, RX_DONE, 0));
    EthernetPoll(&g_controller.Adapter);
    CHECK(slots[0]->Completions == 1 && slots[0]->Status == OS_EOK);
    DestroyAndCheck(&g_controller, card);
}

// A frame sent and one received on a running controller.
static void
CheckTraffic(E1000eController_t* controller, struct Card* card)
{
    EthernetSlot_t* transmit = NewSlot(false, 200);
    EthernetSlot_t* receive = NewSlot(true, 2048);
    unsigned        sent = card->SentCount;
    uint8_t         frame[300];

    MakeFrame(transmit->Bytes, g_broadcast, 200, sent);
    CHECK(Submit(controller, transmit) == OS_EOK && Submit(controller, receive) == OS_EOK);
    MakeFrame(frame, controller->Mac, 300, sent);
    CHECK(ModelReceive(card, frame, 300, RX_DONE, 0));
    EthernetPoll(&controller->Adapter);
    CHECK(card->SentCount == sent + 1 && transmit->Completions == 1 && transmit->Status == OS_EOK);
    CHECK(receive->Completions == 1 && receive->Status == OS_EOK && !memcmp(receive->Bytes, frame, 300));
}

static void
TestRefusedSlots(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* transmit = NewSlot(false, 14);
    EthernetSlot_t* receive = NewSlot(true, 2048);
    uint8_t         frame[60];

    // Slots the card cannot reach, or that are too small.
    card->Writes = 0;
    transmit->Mapped = receive->Mapped = false;
    CHECK(Submit(&g_controller, transmit) == OS_EINVALPARAMS && Submit(&g_controller, receive) == OS_EINVALPARAMS);
    CHECK(transmit->Bytes[14] == 0xEE);
    transmit->Mapped = receive->Mapped = true;
    transmit->Space = 59;
    receive->Space = 1521;
    CHECK(Submit(&g_controller, transmit) == OS_EINVALPARAMS && Submit(&g_controller, receive) == OS_EINVALPARAMS);
    CHECK(transmit->Bytes[14] == 0xEE);

    // The DMA layer refuses.
    transmit->Space = 60;
    receive->Space = 1522;
    g_beginFails = 2;
    CHECK(Submit(&g_controller, transmit) == OS_EOOM && Submit(&g_controller, receive) == OS_EOOM);
    CHECK(card->Writes == 0 && g_errors == 2);

    // The smallest slots that fit are taken.
    CHECK(Submit(&g_controller, transmit) == OS_EOK && Submit(&g_controller, receive) == OS_EOK);
    CHECK(card->SentCount == 1 && *Reg(card, RDT) == 1);
    DestroyAndCheck(&g_controller, card);

    // The RX ring is never fuller than 255 slots.
    card = CreateRunning();
    for (int i = 0; i < 255; i++) {
        CHECK(Submit(&g_controller, NewSlot(true, 2048)) == OS_EOK);
    }
    CHECK(Submit(&g_controller, NewSlot(true, 2048)) == OS_EBUSY && *Reg(card, RDT) == 255);
    DestroyAndCheck(&g_controller, card);

    // A received slot cannot be taken back: it completes with the error.
    card = CreateRunning();
    receive = NewSlot(true, 2048);
    CHECK(Submit(&g_controller, receive) == OS_EOK);
    MakeFrame(frame, g_controller.Mac, 60, 1);
    CHECK(ModelReceive(card, frame, 60, RX_DONE, 0));
    g_endFails = 1;
    EthernetPoll(&g_controller.Adapter);
    CHECK(receive->Completions == 1 && receive->Status == OS_EDEVFAULT);
    CHECK(card->Common->Drops[EthernetReceiveError] == 1 && card->Common->Faults == 0);

    // A dropped frame whose slot cannot be posted again completes it too.
    receive = NewSlot(true, 2048);
    CHECK(Submit(&g_controller, receive) == OS_EOK && ModelReceive(card, frame, 60, RX_DONE, ERROR_CRC));
    g_beginFails = 1;
    card->ReceiveTails = 0;
    EthernetPoll(&g_controller.Adapter);
    CHECK(receive->Completions == 1 && receive->Status == OS_EOOM && card->ReceiveTails == 0);

    // A failed tail write in the poll faults the session.
    receive = NewSlot(true, 2048);
    CHECK(Submit(&g_controller, receive) == OS_EOK && ModelReceive(card, frame, 60, RX_DONE, ERROR_CRC));
    g_failWrite = g_writes + 1;
    EthernetPoll(&g_controller.Adapter);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_EDEVFAULT && receive->Accepted);
    DestroyAndCheck(&g_controller, card);
}

// Most slots in one batch of the common code (ETHERNET_BATCH).
#define BATCH_SLOTS 16

static void
TestBatches(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* transmit[BATCH_SLOTS];
    EthernetSlot_t* receive[BATCH_SLOTS];
    uint8_t         frame[100];

    for (int i = 0; i < BATCH_SLOTS; i++) {
        transmit[i] = NewSlot(false, 100);
        receive[i] = NewSlot(true, 2048);
        MakeFrame(transmit[i]->Bytes, g_broadcast, 100, i);
    }

    // Enough rounds for both rings to wrap. The card sees nothing of a batch
    // before its end, which costs one tail write.
    for (unsigned round = 1; round <= 40; round++) {
        card->Reads = card->Writes = card->TransmitTails = card->ReceiveTails = 0;
        for (int i = 0; i < BATCH_SLOTS; i++) {
            CHECK(Queue(&g_controller, transmit[i]) == OS_EOK);
        }
        CHECK(card->Writes == 0 && card->SentCount == (round - 1) * BATCH_SLOTS);
        EndBatch(&g_controller);
        CHECK(card->Reads == 0 && card->Writes == 1 && card->TransmitTails == 1);
        CHECK(card->SentCount == round * BATCH_SLOTS);

        for (int i = 0; i < BATCH_SLOTS; i++) {
            CHECK(Queue(&g_controller, receive[i]) == OS_EOK);
        }
        CHECK(card->Writes == 1 && *Reg(card, RDT) == (round - 1) * BATCH_SLOTS % RING_COUNT);
        EndBatch(&g_controller);
        CHECK(card->Reads == 0 && card->Writes == 2 && card->ReceiveTails == 1);
        CHECK(*Reg(card, RDT) == round * BATCH_SLOTS % RING_COUNT);

        // Every slot of both batches is used.
        for (int i = 0; i < BATCH_SLOTS; i++) {
            CHECK(!memcmp(card->Sent[((round - 1) * BATCH_SLOTS + i) % TX_RING_COUNT], transmit[i]->Bytes, 100));
            MakeFrame(frame, g_controller.Mac, 100, round + i);
            CHECK(ModelReceive(card, frame, 100, RX_DONE, 0));
        }
        EthernetPoll(&g_controller.Adapter);
        for (int i = 0; i < BATCH_SLOTS; i++) {
            MakeFrame(frame, g_controller.Mac, 100, round + i);
            CHECK(transmit[i]->Completions == round && transmit[i]->Status == OS_EOK);
            CHECK(receive[i]->Completions == round && !memcmp(receive[i]->Bytes, frame, 100));
        }
    }

    // Slots of both directions cost one write of each tail. The common code keeps
    // the directions in batches of their own, but the driver does not rely on it.
    card->Writes = card->TransmitTails = card->ReceiveTails = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(Queue(&g_controller, transmit[i]) == OS_EOK && Queue(&g_controller, receive[i]) == OS_EOK);
    }
    CHECK(card->Writes == 0);
    EndBatch(&g_controller);
    CHECK(card->Writes == 2 && card->TransmitTails == 1 && card->ReceiveTails == 1);
    EthernetPoll(&g_controller.Adapter);
    CHECK(transmit[2]->Completions == 41 && receive[2]->Accepted);

    // A batch without an accepted slot writes nothing. One refused slot does not
    // keep the others from the card.
    card->Writes = card->TransmitTails = card->ReceiveTails = 0;
    transmit[0]->Mapped = receive[3]->Mapped = false;
    CHECK(Queue(&g_controller, transmit[0]) == OS_EINVALPARAMS);
    CHECK(Queue(&g_controller, receive[3]) == OS_EINVALPARAMS);
    EndBatch(&g_controller);
    CHECK(card->Writes == 0);
    CHECK(Queue(&g_controller, transmit[1]) == OS_EOK && Queue(&g_controller, transmit[0]) == OS_EINVALPARAMS);
    EndBatch(&g_controller);
    CHECK(card->Writes == 1 && card->TransmitTails == 1);
    EthernetPoll(&g_controller.Adapter);
    CHECK(transmit[1]->Completions == 42 && g_errors == 0 && card->Common->Faults == 0);
    DestroyAndCheck(&g_controller, card);
}

static void
TestBatchStop(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* transmit[3];
    EthernetSlot_t* receive[3];

    for (int i = 0; i < 3; i++) {
        transmit[i] = NewSlot(false, 60);
        receive[i] = NewSlot(true, 2048);
    }

    // A stop between two batches. The next run starts at the first descriptor.
    card->TxJam = true;
    for (int i = 0; i < 3; i++) {
        CHECK(Queue(&g_controller, transmit[i]) == OS_EOK);
    }
    EndBatch(&g_controller);
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && transmit[2]->Status == OS_ECANCELLED);
    card->TxJam = false;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CHECK(Queue(&g_controller, transmit[0]) == OS_EOK && Queue(&g_controller, transmit[1]) == OS_EOK);
    EndBatch(&g_controller);
    CHECK(card->SentCount == 2 && *Reg(card, TDT) == 2);
    EthernetPoll(&g_controller.Adapter);
    CHECK(transmit[0]->Completions == 2 && transmit[1]->Completions == 2);

    // Slots that were never handed over are cancelled as well, and the stop
    // leaves no tail write behind for the next run.
    CHECK(Queue(&g_controller, transmit[0]) == OS_EOK && Queue(&g_controller, receive[0]) == OS_EOK);
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && card->SentCount == 2);
    CHECK(transmit[0]->Completions == 3 && transmit[0]->Status == OS_ECANCELLED);
    CHECK(receive[0]->Completions == 1 && receive[0]->Status == OS_ECANCELLED);
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    card->Writes = 0;
    EndBatch(&g_controller);
    CHECK(card->Writes == 0);
    CheckTraffic(&g_controller, card);

    // The start hands over the slots of the batches before it. If it fails, a
    // later batch does not do that instead.
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && Prepare(&g_controller) == OS_EOK);
    card->Writes = 0;
    CHECK(Queue(&g_controller, receive[0]) == OS_EOK && Queue(&g_controller, receive[1]) == OS_EOK);
    EndBatch(&g_controller);
    CHECK(card->Writes == 0);
    card->ReceiverStaysOff = true;
    CHECK(Start(&g_controller) == OS_EDEVFAULT);
    EthernetFault(&g_controller.Adapter, OS_EDEVFAULT);
    card->Writes = 0;
    CHECK(Submit(&g_controller, receive[2]) == OS_EDEVFAULT && card->Writes == 0);
    card->ReceiverStaysOff = false;
    DestroyAndCheck(&g_controller, card);
}

// The tail write at the end of a batch fails, once for each direction. The
// session faults, and the slots stay with the card until the stop.
static void
TestBatchFailures(void)
{
    struct Card*    card;
    EthernetSlot_t* slots[3];

    for (int receive = 0; receive < 2; receive++) {
        card = CreateRunning();
        for (int i = 0; i < 3; i++) {
            slots[i] = NewSlot(receive, receive ? 2048 : 60);
        }
        CHECK(Queue(&g_controller, slots[0]) == OS_EOK && Queue(&g_controller, slots[1]) == OS_EOK);
        g_failWrite = g_writes + 1;
        EndBatch(&g_controller);
        CHECK(g_failedOffset == (receive ? RDT : TDT) && g_failedValue == 2 && g_errors == 1);
        CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_EDEVFAULT);

        // The next batch is refused, and does not repeat the write.
        card->Writes = 0;
        CHECK(Submit(&g_controller, slots[2]) == OS_EDEVFAULT && card->Writes == 0);
        for (int i = 0; i < 2; i++) {
            CHECK(slots[i]->Accepted && slots[i]->RangeOpen && !slots[i]->Completions);
        }
        CHECK(card->Common->Faults == 1 && card->SentCount == 0);

        CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
        for (int i = 0; i < 2; i++) {
            CHECK(slots[i]->Completions == 1 && slots[i]->Status == OS_ECANCELLED);
        }
        card->Common->Faulted = false;
        CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
        CheckTraffic(&g_controller, card);
        DestroyAndCheck(&g_controller, card);
    }
}

static void
Wait(uint64_t milliseconds)
{
    g_time += milliseconds * 1000;
}

static void
TestStall(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[3];

    for (int i = 0; i < 3; i++) {
        slots[i] = NewSlot(false, 60);
    }

    // The clock starts with the first frame, not at the start of the queues.
    Wait(60000);
    E1000eControllerProcess(&g_controller);
    card->TxJam = true;
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    Wait(3000);
    CHECK(Submit(&g_controller, slots[1]) == OS_EOK);
    Wait(2000);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 0);

    // A finished frame restarts it.
    card->TxJam = false;
    ModelTransmit(card);
    card->TxJam = true;
    CHECK(Submit(&g_controller, slots[2]) == OS_EOK);
    E1000eControllerProcess(&g_controller);
    CHECK(slots[1]->Completions == 1);
    Wait(5000);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 0 && g_errors == 0);
    Wait(1);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_ETIMEOUT);
    CHECK(Logged("no TX progress for 5000 ms, producer=3 consumer=2 TDH=2 TDT=3"));

    // A second frame on a busy ring does not restart the clock.
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slots[2]->Status == OS_ECANCELLED);
    card->Common->Faulted = false;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    Wait(3000);
    CHECK(Submit(&g_controller, slots[1]) == OS_EOK);
    Wait(2001);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 2);

    // An empty ring does not stall. The client restarts the queues.
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
    card->Common->Faulted = false;
    card->TxJam = false;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CheckTraffic(&g_controller, card);
    Wait(60000);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 2);
    DestroyAndCheck(&g_controller, card);
}

static void
TestLinkDown(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[2];
    uint32_t        link = card->LinkBits;
    // Milliseconds that a PCH card may take for the steps after the link came up.
    uint64_t        linkTime = ModelIsPch() ? 50 : 0;

    // The cable goes. The frame waits in the ring for as long as it takes, and
    // more frames are taken.
    card->LinkBits = 0;
    Wait(1000);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Link.Carrier == 0);
    slots[0] = NewSlot(false, 60);
    slots[1] = NewSlot(false, 60);
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    for (int i = 0; i < 100; i++) {
        Wait(1000);
        E1000eControllerProcess(&g_controller);
    }
    CHECK(Submit(&g_controller, slots[1]) == OS_EOK);
    CHECK(card->Common->Faults == 0 && card->SentCount == 0 && slots[0]->Accepted && slots[1]->Accepted);

    // The cable is back. The stall clock starts then, and the frames go out.
    card->LinkBits = link;
    Wait(1000);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Link.Carrier == 1 && card->Common->Faults == 0);
    ModelTransmit(card);
    E1000eControllerProcess(&g_controller);
    CHECK(card->SentCount == 2 && slots[0]->Status == OS_EOK && slots[1]->Completions == 1);

    // A card that does not go on by itself is caught by the stall check.
    card->TxJam = true;
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    card->LinkBits = 0;
    Wait(1000);
    E1000eControllerProcess(&g_controller);
    Wait(9000);
    E1000eControllerProcess(&g_controller);
    card->LinkBits = link;
    Wait(5000 - linkTime);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 0);
    Wait(1 + linkTime);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->LastFault == OS_ETIMEOUT);
    DestroyAndCheck(&g_controller, card);
}

static void
TestStop(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* transmit = NewSlot(false, 60);
    EthernetSlot_t* receive = NewSlot(true, 2048);
    unsigned        resets;
    oserr_t         status = OS_EDEVFAULT;

    card->TxJam = true;
    CHECK(Submit(&g_controller, transmit) == OS_EOK && Submit(&g_controller, receive) == OS_EOK);

    // A stop that fails keeps every slot and the state, and can be repeated.
    card->StuckResets = 2;
    for (int i = 0; i < 2; i++) {
        CHECK(EthernetQueuesReset(&g_controller.Adapter) == ModelStuckStatus());
        CHECK(g_controller.Queues.State == E1000E_QUEUES_RUNNING);
        CHECK(transmit->RangeOpen && receive->RangeOpen && !transmit->Completions && !receive->Completions);
        CHECK(g_controller.Queues.Transmit.Slots[0] == transmit && g_controller.Queues.Receive.Slots[0] == receive);
    }
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
    CHECK(g_controller.Queues.State == E1000E_QUEUES_STOPPED);
    CHECK(transmit->Status == OS_ECANCELLED && receive->Status == OS_ECANCELLED);
    CHECK(g_controller.Queues.Transmit.Slots[0] == NULL && g_controller.Queues.Receive.Slots[0] == NULL);
    CHECK(!(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1)) && card->Rings != NULL);

    // The stopped adapter still follows its link, and keeps the driver bit. A PCH
    // card has negotiated a new link.
    ClearLog();
    Wait(1000);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Link.Carrier == 1 && (ModelIsPch() || g_log[0] == 0) && (*Reg(card, CTRL_EXT) & BIT(28)));

    // The adapter runs again.
    card->TxJam = false;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CheckTraffic(&g_controller, card);

    // A stop whose MAC setup fails afterwards still has stopped the card. Move
    // the failing write forward until it hits a chip fix behind the reset.
    resets = card->Resets;
    for (unsigned i = 1; card->Resets == resets || g_failedOffset != TARC0; i++) {
        CHECK(i < (ModelIsPch() ? 200U : 30U));
        g_failWrite = 0;
        CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
        resets = card->Resets;
        g_failWrite = g_writes + i;
        ClearLog();
        status = EthernetQueuesReset(&g_controller.Adapter);
    }
    CHECK(status == OS_EOK && g_controller.Queues.State == E1000E_QUEUES_STOPPED);
    CHECK(Logged("the link may read as down"));
    g_failWrite = 0;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CheckTraffic(&g_controller, card);
    DestroyAndCheck(&g_controller, card);
}

// Fail every register write and every wait of prepare and start in turn, and the
// ring allocation. The queues can always be stopped and started again.
static void
TestQueueFailures(void)
{
    struct Card* card = Create();
    unsigned     writes = g_writes, waits = g_waits;
    unsigned     tolerated = 0;
    oserr_t      status;

    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    writes = g_writes - writes;
    waits = g_waits - waits;
    DestroyAndCheck(&g_controller, card);
    CHECK(writes > 100 && waits > 5);

    for (unsigned i = 1; i <= writes + waits + 1; i++) {
        card = Create();
        if (i <= writes) {
            g_failWrite = g_writes + i;
        } else if (i <= writes + waits) {
            g_failWait = g_waits + i - writes;
        } else {
            g_failure = FailAllocate;
        }
        status = Prepare(&g_controller);
        if (status == OS_EOK) {
            status = Start(&g_controller);
        }
        if (status == OS_EOK) {
            // Only the PHY access flag of the reset may be missing. A PCH card can
            // also miss a PHY setting, which is logged.
            CHECK(ModelIsPch() ? g_errors >= 1 && g_warnings >= 1 :
                i <= writes && g_failedOffset == EXTCNF_CTRL && (g_failedValue & BIT(5)));
            tolerated++;
        } else if (ModelIsPch() && g_failedOffset == EXTCNF_CTRL && !(g_failedValue & BIT(5))) {
            // The PHY access flag was not given back, so the next access waits for it
            // in vain. The next reset clears it.
            CHECK(g_errors >= 1 && (status == OS_ETIMEOUT || status == OS_EDEVFAULT));
        } else {
            CHECK(g_errors >= 1 && status == (g_failure == FailAllocate ? OS_EOOM : OS_EDEVFAULT));
        }
        g_failWrite = g_failWait = 0;
        g_failure = FailNone;
        if (i & 1) {
            CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
            CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
            CheckTraffic(&g_controller, card);
        }
        DestroyAndCheck(&g_controller, card);
    }
    CHECK(ModelIsPch() ? tolerated > 1 : tolerated == 1);

    // An engine that does not start is noticed.
    for (int i = 0; i < 3; i++) {
        card = Create();
        CHECK(Prepare(&g_controller) == OS_EOK);
        card->ReceiverStaysOff = i == 0;
        card->TransmitterStaysOff = i == 1;
        card->Gone = i == 2;
        CHECK(Start(&g_controller) == OS_EDEVFAULT && Logged("did not start"));
        CHECK(g_controller.Queues.State == E1000E_QUEUES_RUNNING);
        card->ReceiverStaysOff = card->TransmitterStaysOff = card->Gone = false;
        DestroyAndCheck(&g_controller, card);
    }
}

// Tear down from each queue state, with each release step failing once.
static void
TestTeardownStates(void)
{
    static const struct {
        enum Failure Failure;
        const char*  Events;
    } cases[] = {
        { FailNone,    "cleanup free close stop unmap" },
        { FailCleanup, "cleanup free close stop unmap" },
        { FailFree,    "cleanup free close stop unmap" },
        { FailClose,   "cleanup free close stop unmap" },
        { FailStop,    "cleanup free close stop stop unmap" },
        { FailUnmap,   "cleanup free close stop unmap" }
    };
    struct Card*    card;
    EthernetSlot_t* slots[2];
    unsigned        resets;

    for (int state = 0; state < 3; state++) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            card = Create();
            card->TxJam = true;
            CHECK(Prepare(&g_controller) == OS_EOK);
            slots[0] = NewSlot(true, 2048);
            slots[1] = NewSlot(false, 60);
            CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
            if (state == 2) {
                CHECK(Start(&g_controller) == OS_EOK && Submit(&g_controller, slots[1]) == OS_EOK);
            } else if (state == 0) {
                CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
            }

            resets = card->Resets;
            g_failure = cases[i].Failure;
            if (g_failure != FailNone) {
                CHECK(E1000eControllerDestroy(&g_controller) == OS_EBUSY);
                CHECK(g_controller.State == (g_failure == FailUnmap ? E1000E_STATE_UNMAPPING : E1000E_STATE_STOPPED));
                CHECK(EthernetFindDevice(7) == NULL && card->Mapped);
            }
            g_failure = FailNone;
            DestroyAndCheck(&g_controller, card);
            CHECK(card->Resets == resets + 1 && TornDown(card, cases[i].Events));
            CHECK(slots[0]->Completions == 1 && slots[1]->Completions == (state == 2 ? 1U : 0U));

            // The firmware has the card back.
            CHECK(!(*Reg(card, CTRL_EXT) & BIT(28)));
        }
    }

    // The driver bit is cleared before the final reset, and a failed write is
    // tried again.
    card = CreateRunning();
    resets = card->Resets;
    g_failWrite = g_writes + 1;
    CHECK(E1000eControllerDestroy(&g_controller) == OS_EDEVFAULT && g_failedOffset == CTRL_EXT);
    CHECK(!(g_failedValue & BIT(28)) && card->Resets == resets && g_controller.State == E1000E_STATE_STOPPING);
    DestroyAndCheck(&g_controller, card);
    CHECK(card->DriverBitAtReset == 0);
}

static void
TestLostCard(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slot = NewSlot(true, 2048);
    unsigned        reads, writes;

    // The card is noticed by the next pass when that reads the causes, and
    // otherwise by the next link read. The session faults once. After that the
    // card is left alone, and the link is read every 10 seconds.
    CHECK(Submit(&g_controller, slot) == OS_EOK);
    card->Gone = true;
    if (g_offeredModes) {
        Wait(1000);
    }
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_EDEVFAULT);
    CHECK(g_errors == 1 && Logged("the card stopped answering register reads"));
    CHECK(slot->Accepted && slot->RangeOpen);
    CHECK(card->Common->Drops[EthernetReceiveNoBuffer] == 0 && card->Common->Drops[EthernetReceiveError] == 0);
    reads = card->Reads;
    for (int i = 0; i < 999; i++) {
        Wait(10);
        E1000eControllerProcess(&g_controller);
    }
    CHECK(card->Reads == reads && g_errors == 1);
    Wait(10);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Reads == reads + 1);

    // The stop cannot be confirmed, so the slot is kept.
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EDEVFAULT && slot->RangeOpen && !slot->Completions);
    CHECK(g_controller.Hardware == E1000E_HARDWARE_LOST && g_controller.State == E1000E_STATE_READY);

    // The card is back in time: the stop works, and the adapter runs again.
    card->Gone = false;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slot->Completions == 1);
    CHECK(g_controller.Hardware == E1000E_HARDWARE_IDENTIFIED);
    card->Common->Faulted = false;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CheckTraffic(&g_controller, card);

    // The card is gone at the teardown. Bus mastering goes off and everything
    // the card could reach is kept. This ends the retries.
    CHECK(Submit(&g_controller, slot) == OS_EOK);
    card->Gone = true;
    ClearLog();
    CHECK(E1000eControllerShutdown(&g_controller) == OS_EDEVFAULT);
    CHECK(g_controller.State == E1000E_STATE_ABANDONED && !strcmp(card->Events, "stop "));
    CHECK((card->Source != NULL) == (g_offeredModes != 0));
    CHECK(Logged("kept for good") && !Logged("trying again") && g_controller.Teardown.Failures == 0);
    CHECK(card->Rings != NULL && card->DmaOpen && card->Mapped && !card->Started);
    CHECK(slot->RangeOpen && !card->Common->Registered);

    reads = card->Reads;
    writes = card->Writes;
    ClearLog();
    Wait(60000);
    CHECK(E1000eControllerProcess(&g_controller) == E1000E_IDLE_INTERVAL_MS);
    CHECK(E1000eControllerDestroy(&g_controller) == OS_EDEVFAULT);
    CHECK(card->Reads == reads && card->Writes == writes && card->Stops == 1 && g_log[0] == 0);
    DropKeptMemory(card);

    // The memory is kept as well when bus mastering cannot be turned off.
    card = CreateRunning();
    card->Gone = true;
    g_failure = FailStop;
    CHECK(E1000eControllerDestroy(&g_controller) == OS_EDEVFAULT);
    CHECK(g_controller.State == E1000E_STATE_ABANDONED && card->Rings != NULL && Logged("stopping the PCI device"));
    DropKeptMemory(card);

    // A reset that fails for another reason after the card came back is retried.
    card = CreateRunning();
    card->Gone = true;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EDEVFAULT);
    card->Gone = false;
    card->StuckResets = 1;
    CHECK(E1000eControllerDestroy(&g_controller) == ModelStuckStatus());
    CHECK(g_controller.State == E1000E_STATE_STOPPING);
    DestroyAndCheck(&g_controller, card);
}

// Two cards in the module, both carrying frames.
static void
TestTwoCards(void)
{
    E1000eController_t* controllers[2];

    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    for (int i = 0; i < 2; i++) {
        Register(&g_cards[i]);
        CHECK(EthernetFindDevice(g_cards[i].Id) != NULL);
        controllers[i] = EthernetFindDevice(g_cards[i].Id)->Controller;
        CHECK(Prepare(controllers[i]) == OS_EOK && Start(controllers[i]) == OS_EOK);
    }
    CHECK(controllers[0] != controllers[1] && g_cards[0].Rings != g_cards[1].Rings);
    for (int i = 0; i < 6; i++) {
        CheckTraffic(controllers[i & 1], &g_cards[i & 1]);
    }
    CHECK(g_cards[0].SentCount == 3 && g_cards[1].SentCount == 3);

    // The poll worker empties the rings of both. One card failing leaves the
    // other running.
    for (int i = 0; i < 2; i++) {
        EthernetSlot_t* slot = NewSlot(false, 60);

        CHECK(Submit(controllers[i], slot) == OS_EOK);
        Run(1);
        CHECK(slot->Completions == 1 && g_periods[0] == PassInterval() * 1000);
    }
    g_cards[0].Gone = true;
    Wait(1000);
    Run(1);
    CHECK(g_cards[0].Common->Faulted && !g_cards[1].Common->Faulted);
    CheckTraffic(controllers[1], &g_cards[1]);

    // Unloading ends although the first card never confirms its reset, and the
    // second card is released. The kept controller stays in the module, so this
    // is the last test that uses the module.
    g_periodCount = 0;
    OnUnload();
    CHECK(g_periodCount == 0 && controllers[0]->State == E1000E_STATE_ABANDONED);
    CHECK(!g_cards[1].Prepared && !g_cards[1].Mapped && g_cards[1].Rings == NULL && g_cards[0].Rings != NULL);
    DropKeptMemory(&g_cards[0]);
}

void
TestRings(void)
{
    static const uint32_t modes[] = { INTERRUPT_STRATEGY_MSI, INTERRUPT_STRATEGY_INTx, 0 };

    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        g_offeredModes = modes[i];
        TestPrepare();
        TestTransmit();
        TestTransmitRing();
        TestReceive();
        TestReceiveDrops();
        TestRefusedSlots();
        TestBatches();
        TestBatchStop();
        TestBatchFailures();
        TestStall();
        TestLinkDown();
        TestStop();
        TestQueueFailures();
        TestTeardownStates();
        TestLostCard();
    }
    g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;
    TestTwoCards();
}
