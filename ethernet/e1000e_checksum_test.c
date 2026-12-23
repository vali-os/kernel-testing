// Tests of the checksum offload of the e1000e driver: frames whose TCP or UDP
// checksum the card fills in, requests it cannot serve, the TX ring with frames
// that take two descriptors, and the checksum results of received frames. Runs as
// part of e1000e_test.c, against the model in e1000e_model.c, once with an
// interrupt and once by polling.

#include "e1000e_model.h"

#define VERIFIED CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED

#define PROTOCOL_ICMP 1
#define PROTOCOL_TCP  6
#define PROTOCOL_UDP  17

// Frame offset of the TCP or UDP header, and the offset of the checksum field
// inside the header.
#define TRANSPORT 34U
#define TCP_FIELD 16U
#define UDP_FIELD 6U

static E1000eController_t g_controller;
static BusDevice_t        g_device;

static struct Card*
CreateRunning(void)
{
    struct Card* card = &g_cards[0];

    ResetModel();
    CHECK(CreateWith(&g_controller, &g_device, card) == OS_EOK);
    E1000eControllerProcess(&g_controller);
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    ModelSettle(&g_controller);
    ClearLog();
    return card;
}

static uint32_t
FieldOf(uint8_t protocol)
{
    return TRANSPORT + (protocol == PROTOCOL_TCP ? TCP_FIELD : UDP_FIELD);
}

static uint16_t
Read16(const uint8_t* bytes)
{
    return (uint16_t)(bytes[0] << 8 | bytes[1]);
}

static void
Write16(uint8_t* bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

// Build a frame with an IPv4 packet of the given protocol. The checksum field
// holds the sum of the pseudo-header, as netd leaves it for the card.
static void
MakePacket(uint8_t* frame, uint8_t protocol, uint32_t length, unsigned seed)
{
    MakeFrame(frame, g_controller.Mac, length, seed);
    Write16(frame + 12, 0x0800);
    frame[14] = 0x45;
    Write16(frame + 16, (uint16_t)(length - 14));
    Write16(frame + 20, 0);
    frame[23] = protocol;
    Write16(frame + 24, 0);
    Write16(frame + 24, (uint16_t)~ModelSum(frame + 14, 20, 0));
    if (protocol == PROTOCOL_UDP) {
        Write16(frame + TRANSPORT + 4, (uint16_t)(length - TRANSPORT));
    }
    if (protocol != PROTOCOL_ICMP) {
        Write16(frame + FieldOf(protocol), ModelPseudoSum(frame));
    }
}

// Finish the checksum of a packet from MakePacket in software.
static void
FinishPacket(uint8_t* frame, uint32_t length)
{
    uint32_t field = FieldOf(frame[23]);

    Write16(frame + field, (uint16_t)~ModelSum(frame + TRANSPORT, length - TRANSPORT, 0));
}

static void
Request(EthernetSlot_t* slot, uint8_t protocol)
{
    slot->Request.Start = TRANSPORT;
    slot->Request.Offset = protocol == PROTOCOL_TCP ? TCP_FIELD : UDP_FIELD;
    slot->Request.Udp = protocol == PROTOCOL_UDP;
}

static EthernetSlot_t*
NewPacket(uint8_t protocol, uint32_t length, unsigned seed)
{
    EthernetSlot_t* slot = NewSlot(false, length);

    MakePacket(slot->Bytes, protocol, length, seed);
    Request(slot, protocol);
    return slot;
}

static void
TestTransmitChecksum(void)
{
    // A TCP segment and a UDP datagram without data, both sides of the smallest
    // frame, an odd length and the largest frame.
    static const struct {
        uint8_t  Protocol;
        uint32_t Length;
    } cases[] = {
        { PROTOCOL_TCP, 54 },
        { PROTOCOL_TCP, 59 },
        { PROTOCOL_TCP, 60 },
        { PROTOCOL_TCP, 1514 },
        { PROTOCOL_UDP, 42 },
        { PROTOCOL_UDP, 61 },
        { PROTOCOL_UDP, 1514 }
    };
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slot;
    uint8_t         before[2048];
    uint8_t         expected[2048];

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        slot = NewPacket(cases[i].Protocol, cases[i].Length, i);
        memcpy(before, slot->Bytes, sizeof(before));
        memcpy(expected, slot->Bytes, cases[i].Length);
        FinishPacket(expected, cases[i].Length);
        CHECK(memcmp(expected, before, cases[i].Length));

        // One tail write hands both descriptors over. The slot is not changed, and
        // the descriptor names the length without padding.
        card->Reads = card->Writes = card->TransmitTails = 0;
        CHECK(Submit(&g_controller, slot) == OS_EOK);
        CHECK(card->Reads == 0 && card->Writes == 1 && card->TransmitTails == 1);
        CHECK(card->SentCount == i + 1 && card->Contexts == i + 1 && card->SentLength[i] == cases[i].Length);
        CHECK(!memcmp(slot->Bytes, before, sizeof(before)));

        // The frame on the wire has the right checksum and is otherwise the same.
        CHECK(!memcmp(card->Sent[i], expected, cases[i].Length));
        CHECK(ModelSum(card->Sent[i] + TRANSPORT, cases[i].Length - TRANSPORT, ModelPseudoSum(expected)) == 0xFFFF);

        // Both descriptors are free again after one pass.
        EthernetPoll(&g_controller.Adapter);
        CHECK(slot->Completions == 1 && slot->Status == OS_EOK && slot->CompletedLength == cases[i].Length);
        CHECK(g_controller.Queues.Transmit.Consumer == 2 * (i + 1));
    }

    // A frame without a request is left as it is, also right after one with a
    // request, and takes one descriptor.
    slot = NewPacket(PROTOCOL_TCP, 100, 50);
    memset(&slot->Request, 0, sizeof(slot->Request));
    memcpy(before, slot->Bytes, sizeof(before));
    CHECK(Submit(&g_controller, slot) == OS_EOK && card->Contexts == 7);
    CHECK(!memcmp(card->Sent[7], before, 100));
    CHECK(g_controller.Queues.Transmit.Producer == 15);
    DestroyAndCheck(&g_controller, card);
}

// A sum of zero is sent as 0xFFFF in a UDP frame only, where zero means that the
// sender computed no checksum.
static void
TestZeroChecksum(void)
{
    static const uint8_t protocols[] = { PROTOCOL_TCP, PROTOCOL_UDP };
    struct Card*         card = CreateRunning();
    EthernetSlot_t*      slot;

    for (int i = 0; i < 2; i++) {
        // The last word of the frame makes up what is missing to 0xFFFF.
        slot = NewPacket(protocols[i], 80, 3);
        Write16(slot->Bytes + 78, 0);
        Write16(slot->Bytes + 78, (uint16_t)~ModelSum(slot->Bytes + TRANSPORT, 80 - TRANSPORT, 0));
        CHECK(ModelSum(slot->Bytes + TRANSPORT, 80 - TRANSPORT, 0) == 0xFFFF);

        CHECK(Submit(&g_controller, slot) == OS_EOK);
        CHECK(Read16(card->Sent[i] + FieldOf(protocols[i])) == (protocols[i] == PROTOCOL_UDP ? 0xFFFF : 0));
    }
    DestroyAndCheck(&g_controller, card);
}

static void
TestChecksumLimits(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slot = NewSlot(false, 600);
    uint8_t         rings[TX_RING_BYTES + RING_BYTES];
    uint8_t         bytes[2048];
    uint16_t        sum;

    // The largest field position that fits the descriptor.
    MakeFrame(slot->Bytes, g_controller.Mac, 600, 9);
    slot->Request.Start = 200;
    slot->Request.Offset = 55;
    sum = (uint16_t)~ModelSum(slot->Bytes + 200, 400, 0);
    CHECK(Submit(&g_controller, slot) == OS_EOK && card->ContextStart == 200 && card->ContextField == 255);
    CHECK(card->Sent[0][255] == sum >> 8 && card->Sent[0][256] == (uint8_t)sum);
    EthernetPoll(&g_controller.Adapter);
    CHECK(slot->Completions == 1);

    // One byte further is refused. So is a sum that does not fit 16 bits.
    // Nothing is written to the slot, the ring or the card.
    memcpy(rings, card->Rings, sizeof(rings));
    memcpy(bytes, slot->Bytes, sizeof(bytes));
    card->Writes = 0;
    slot->Request.Offset = 56;
    CHECK(Submit(&g_controller, slot) == OS_ENOTSUPPORTED);
    slot->Request.Start = 300;
    slot->Request.Offset = 0;
    CHECK(Submit(&g_controller, slot) == OS_ENOTSUPPORTED);
    CHECK(card->Writes == 0 && !memcmp(rings, card->Rings, sizeof(rings)));
    CHECK(!memcmp(bytes, slot->Bytes, sizeof(bytes)) && g_controller.Queues.Transmit.Producer == 2);

    // The shortest frame the common code can pass on. The card pads frames from
    // 17 bytes on, so the driver adds one zero byte.
    slot = NewSlot(false, 16);
    MakeFrame(slot->Bytes, g_controller.Mac, 16, 9);
    slot->Request.Start = 14;
    CHECK(Submit(&g_controller, slot) == OS_EOK && card->SentLength[1] == 17);
    CHECK(slot->Bytes[16] == 0 && slot->Bytes[17] == 0xEE);
    EthernetPoll(&g_controller.Adapter);
    CHECK(slot->CompletedLength == 16);

    // A DMA failure leaves no context descriptor behind.
    slot = NewPacket(PROTOCOL_TCP, 100, 1);
    g_beginFails = 1;
    CHECK(Submit(&g_controller, slot) == OS_EOOM && g_controller.Queues.Transmit.Producer == 4);
    CHECK(Submit(&g_controller, slot) == OS_EOK && card->SentCount == 3);
    DestroyAndCheck(&g_controller, card);

    // After a failed tail write both descriptors are in the ring, and the slot
    // stays accepted until the stop.
    card = CreateRunning();
    slot = NewPacket(PROTOCOL_TCP, 100, 1);
    g_failWrite = g_writes + 1;
    CHECK(Submit(&g_controller, slot) == OS_EOK && g_failedOffset == TDT);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_EDEVFAULT);
    CHECK(slot->Accepted && g_controller.Queues.Transmit.Producer == 2);
    DestroyAndCheck(&g_controller, card);
    CHECK(slot->Completions == 1 && slot->Status == OS_ECANCELLED);
}

// The TX ring with frames of two descriptors. 511 of the 512 are usable, so 255
// such frames and one plain frame fill it.
static void
TestChecksumRing(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[255];
    EthernetSlot_t* plain = NewSlot(false, 100);
    EthernetSlot_t* extra;
    uint8_t         expected[100];

    MakeFrame(plain->Bytes, g_controller.Mac, 100, 77);
    extra = NewPacket(PROTOCOL_TCP, 100, 78);
    for (int i = 0; i < 255; i++) {
        slots[i] = NewPacket(i & 1 ? PROTOCOL_UDP : PROTOCOL_TCP, 100, i);
    }

    // Each round starts one descriptor earlier than the one before. In the second
    // round a context is the last descriptor of the ring and its frame the first.
    for (unsigned round = 0; round < 3; round++) {
        card->TxJam = true;
        for (int i = 0; i < 255; i++) {
            CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
        }

        // One descriptor is left. A frame with a request does not fit, and leaves
        // nothing behind. A plain frame takes the last one.
        card->Writes = 0;
        CHECK(Submit(&g_controller, extra) == OS_EBUSY && card->Writes == 0);
        CHECK(Submit(&g_controller, plain) == OS_EOK);
        CHECK(g_controller.Queues.Transmit.Producer == (round + 1) * 511);

        // Nothing is free before the card has sent it.
        EthernetPoll(&g_controller.Adapter);
        CHECK(slots[0]->Completions == round && g_controller.Queues.Transmit.Consumer == round * 511);
        card->TxJam = false;
        ModelTransmit(card);
        CHECK(card->SentCount == (round + 1) * 256 && card->Contexts == (round + 1) * 255);
        for (int i = 0; i < 255; i++) {
            memcpy(expected, slots[i]->Bytes, sizeof(expected));
            FinishPacket(expected, sizeof(expected));
            CHECK(!memcmp(card->Sent[(round * 256 + i) % TX_RING_COUNT], expected, sizeof(expected)));
        }
        EthernetPoll(&g_controller.Adapter);
        for (int i = 0; i < 255; i++) {
            CHECK(slots[i]->Completions == round + 1 && slots[i]->Status == OS_EOK);
        }
        CHECK(plain->Completions == round + 1);
        CHECK(g_controller.Queues.Transmit.Consumer == g_controller.Queues.Transmit.Producer);
    }
    DestroyAndCheck(&g_controller, card);
}

// A batch of frames with and without a request. One tail write hands over all of
// them, and the tail ends behind the data descriptor of the last frame.
static void
TestChecksumBatch(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[3];
    uint8_t         expected[100];

    slots[0] = NewPacket(PROTOCOL_TCP, 100, 0);
    slots[1] = NewSlot(false, 100);
    MakeFrame(slots[1]->Bytes, g_controller.Mac, 100, 1);
    slots[2] = NewPacket(PROTOCOL_UDP, 100, 2);

    // A batch takes five descriptors. 512 is not a multiple of five, so the ring
    // wraps within a batch.
    for (unsigned round = 1; round <= 110; round++) {
        card->Writes = card->TransmitTails = 0;
        for (int i = 0; i < 3; i++) {
            CHECK(Queue(&g_controller, slots[i]) == OS_EOK);
        }
        CHECK(card->Writes == 0 && card->SentCount == (round - 1) * 3 && card->Contexts == (round - 1) * 2);
        EndBatch(&g_controller);
        CHECK(card->Writes == 1 && card->TransmitTails == 1 && *Reg(card, TDT) == round * 5 % TX_RING_COUNT);
        CHECK(card->SentCount == round * 3 && card->Contexts == round * 2);
        memcpy(expected, slots[2]->Bytes, sizeof(expected));
        FinishPacket(expected, sizeof(expected));
        CHECK(!memcmp(card->Sent[(round * 3 - 1) % TX_RING_COUNT], expected, sizeof(expected)));
        EthernetPoll(&g_controller.Adapter);
        CHECK(slots[0]->Completions == round && slots[1]->Completions == round && slots[2]->Completions == round);
    }
    DestroyAndCheck(&g_controller, card);
}

// A sent frame completes while the one behind it waits. The context of the
// waiting frame stays in use as well.
static void
TestChecksumOrder(void)
{
    struct Card*    card = CreateRunning();
    EthernetSlot_t* slots[2];

    slots[0] = NewPacket(PROTOCOL_TCP, 100, 0);
    slots[1] = NewPacket(PROTOCOL_UDP, 100, 1);
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    card->TxJam = true;
    CHECK(Submit(&g_controller, slots[1]) == OS_EOK);
    EthernetPoll(&g_controller.Adapter);
    CHECK(slots[0]->Completions == 1 && slots[1]->Completions == 0);
    CHECK(g_controller.Queues.Transmit.Consumer == 2 && g_controller.Queues.Transmit.Producer == 4);

    // The stop cancels the waiting frame, and a new run starts with an empty ring.
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slots[1]->Status == OS_ECANCELLED);
    card->TxJam = false;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CHECK(Submit(&g_controller, slots[1]) == OS_EOK && card->SentCount == 2);
    EthernetPoll(&g_controller.Adapter);
    CHECK(slots[1]->Completions == 2 && slots[1]->Status == OS_EOK);

    // The stall clock starts with a frame that has a request, too.
    g_time += 60000 * 1000;
    E1000eControllerProcess(&g_controller);
    card->TxJam = true;
    CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
    g_time += 5000 * 1000;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 0);
    g_time += 1000;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_ETIMEOUT);
    DestroyAndCheck(&g_controller, card);
}

// Post a slot, let a frame arrive and return the flags of its completion. Every
// frame here must be delivered, whatever its checksums are.
static uint32_t
Receive(struct Card* card, const uint8_t* frame, uint32_t length, uint8_t status, uint8_t errors)
{
    EthernetSlot_t* slot = NewSlot(true, 2048);

    CHECK(Submit(&g_controller, slot) == OS_EOK);
    if (status == 0) {
        CHECK(ModelReceiveChecked(card, frame, length));
    } else {
        CHECK(ModelReceive(card, frame, length, status, errors));
    }
    EthernetPoll(&g_controller.Adapter);
    CHECK(slot->Completions == 1 && slot->Status == OS_EOK && slot->CompletedLength == length);
    CHECK(!memcmp(slot->Bytes, frame, length));
    CHECK(card->Common->Drops[0] + card->Common->Drops[1] + card->Common->Drops[2] == 0);
    return slot->CompletedFlags;
}

static void
TestReceiveChecksum(void)
{
    // Status and error bits as the card can report them.
    static const struct {
        uint8_t  Status;
        uint8_t  Errors;
        uint32_t Flags;
    } cases[] = {
        // Nothing checked, and only the IPv4 header checked.
        { 0x03, 0x00, 0 },
        { 0x43, 0x00, 0 },
        // TCP, UDP, and UDP with only its own bit.
        { 0x63, 0x00, VERIFIED },
        { 0x73, 0x00, VERIFIED },
        { 0x53, 0x00, VERIFIED },
        // IPv6 has no header checksum.
        { 0x23, 0x00, VERIFIED },
        // The ignore bit.
        { 0x67, 0x00, 0 },
        { 0x77, 0x00, 0 },
        // A wrong TCP or UDP checksum, and a wrong IPv4 header.
        { 0x63, 0x20, 0 },
        { 0x73, 0x20, 0 },
        { 0x63, 0x40, 0 },
        { 0x63, 0x60, 0 }
    };
    static const uint8_t protocols[] = { PROTOCOL_TCP, PROTOCOL_UDP };
    struct Card*         card = CreateRunning();
    uint8_t              frame[100];

    MakePacket(frame, PROTOCOL_TCP, sizeof(frame), 1);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(Receive(card, frame, sizeof(frame), cases[i].Status, cases[i].Errors) == cases[i].Flags);
    }

    // The same with real frames, before and after a reset that turns the check
    // off in the card.
    for (int run = 0; run < 2; run++) {
        for (int i = 0; i < 2; i++) {
            MakePacket(frame, protocols[i], sizeof(frame), i);
            FinishPacket(frame, sizeof(frame));
            CHECK(Receive(card, frame, sizeof(frame), 0, 0) == VERIFIED);

            // One wrong byte in the data, and then in the IPv4 header only.
            frame[90] ^= 1;
            CHECK(Receive(card, frame, sizeof(frame), 0, 0) == 0);
            frame[90] ^= 1;
            frame[22] ^= 1;
            CHECK(Receive(card, frame, sizeof(frame), 0, 0) == 0);
        }

        // UDP without a checksum, another protocol, and ARP.
        MakePacket(frame, PROTOCOL_UDP, sizeof(frame), 4);
        Write16(frame + TRANSPORT + UDP_FIELD, 0);
        CHECK(Receive(card, frame, sizeof(frame), 0, 0) == 0);
        MakePacket(frame, PROTOCOL_ICMP, sizeof(frame), 5);
        CHECK(Receive(card, frame, sizeof(frame), 0, 0) == 0);
        Write16(frame + 12, 0x0806);
        CHECK(Receive(card, frame, sizeof(frame), 0, 0) == 0);

        CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && *Reg(card, RXCSUM) == BIT(13));
        CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
        CHECK(*Reg(card, RXCSUM) == (BIT(8) | BIT(9)));
    }

    // A client that did not enable the feature still gets the frame.
    card->Common->Features = 0;
    MakePacket(frame, PROTOCOL_TCP, sizeof(frame), 1);
    FinishPacket(frame, sizeof(frame));
    CHECK(Receive(card, frame, sizeof(frame), 0, 0) == 0);
    CHECK(g_errors == 0);
    DestroyAndCheck(&g_controller, card);
}

// The log names the features the client enabled.
static void
TestFeatureLog(void)
{
    static const struct {
        uint64_t    Features;
        const char* Text;
    } cases[] = {
        { CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM, "sending: yes, for receiving: yes" },
        { CTT_NETADAPTER_FEATURE_TX_CHECKSUM, "sending: yes, for receiving: no" },
        { CTT_NETADAPTER_FEATURE_RX_CHECKSUM, "sending: no, for receiving: yes" },
        { 0, "sending: no, for receiving: no" }
    };
    struct Card* card = CreateRunning();

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
        card->Common->Features = cases[i].Features;
        ClearLog();
        CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK && Logged(cases[i].Text));
    }
    DestroyAndCheck(&g_controller, card);
}

void
TestChecksums(void)
{
    static const uint32_t modes[] = { INTERRUPT_STRATEGY_MSI, 0 };

    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        g_offeredModes = modes[i];
        TestTransmitChecksum();
        TestZeroChecksum();
        TestChecksumLimits();
        TestChecksumRing();
        TestChecksumBatch();
        TestChecksumOrder();
        TestReceiveChecksum();
        TestFeatureLog();
    }
    g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;
}
